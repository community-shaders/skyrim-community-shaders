#ifndef __HAIR_DEPENDENCY_HLSL__
#define __HAIR_DEPENDENCY_HLSL__

#include "Common/BRDF.hlsli"
#include "Common/Color.hlsli"
#include "Common/Game.hlsli"
#include "Common/LightDisk.hlsli"
#include "Common/Math.hlsli"
#include "Hair/HairShading.hlsli"

namespace Hair
{
	Texture2D<float> TexTangentShift : register(t73);

	// Shift from the noise texture all hair shares
	float SampleTangentShift(float2 uv)
	{
		return TexTangentShift.SampleLevel(SampColorSampler, uv, 0).x - 0.5;
	}

	float3 ShiftWorldNormal(float3 T, float3 N, float n, float2 uv)
	{
		const float shift = SampleTangentShift(uv);
		float3 T_shifted = ShiftTangent(T, N, shift + n);
		float3 N_shifted = normalize(cross(T_shifted, cross(N, T_shifted)));
		return N_shifted;
	}

	// [Scheuermann 2004, "Hair Rendering and Shading"]
	// https://web.engr.oregonstate.edu/~mjb/cs557/Projects/Papers/HairRendering.pdf
	void GetHairDirectLightScheuermann(out float3 dirDiffuse, out float3 dirSpecular, out float3 dirTransmission, float3 T, float3 L, float3 V, float3 N, float3 VN, DirectContext context, float shininess, float shift, float transmissionScale, float3 baseColor)
	{
		const float3 H = normalize(L + V);
		const float oNdotL = dot(N, L);
		const float NdotL = LightDisk::DiffuseCosine(oNdotL, context.lightDisk);
		const float NdotV = saturate(dot(N, V));
		const float VNdotV = dot(VN, V);
		const float VNdotL = dot(VN, L);
		const float satVNdotL = saturate(VNdotL);
		const float HdotV = saturate(dot(H, V));
		const float HdotL = saturate(dot(H, L));
		const float wrapped = 0.5;

		float3 lightColor = context.lightColor * context.detailedShadow;
		float3 softColor = context.lightColor * context.softShadow * context.hairShadow;

		// [Yibing Jiang 2016, "The Process of Creating Volumetric-based Materials in Uncharted 4"]
		// https://advances.realtimerendering.com/s2016
		dirDiffuse = LightDisk::WrappedCosine(oNdotL, wrapped, 1.0, context.lightDisk) / (1 + wrapped);
		float3 scatterColor = pow(baseColor, 0.5);
		dirDiffuse = saturate(scatterColor + NdotL) * dirDiffuse * lightColor * SharedData::hairSpecularSettings.DiffuseMult;

		float3 TshiftPrimary;
		float3 TshiftSecondary;

		if (SharedData::hairSpecularSettings.EnableTangentShift) {
			TshiftPrimary = ShiftTangent(T, N, shift + SharedData::hairSpecularSettings.PrimaryTangentShift);
			TshiftSecondary = ShiftTangent(T, N, shift + SharedData::hairSpecularSettings.SecondaryTangentShift);
		} else {
			TshiftPrimary = T;
			TshiftSecondary = T;
		}

		const float3 primaryAxis = TshiftPrimary - dot(TshiftPrimary, H) * H;
		const float3 secondaryAxis = TshiftSecondary - dot(TshiftSecondary, H) * H;
		// The derivative of normalize(L + V) projects the light's variance onto each shifted tangent.
		const float halfVectorScale = rcp(max(dot(L + V, L + V), 1e-4));
		const float primaryVariance = halfVectorScale * dot(primaryAxis, primaryAxis) *
		                              LightDisk::CosineVariance(dot(primaryAxis, L) * rsqrt(max(dot(primaryAxis, primaryAxis), EPSILON_LENGTH_SQ)), context.lightDisk);
		const float secondaryVariance = halfVectorScale * dot(secondaryAxis, secondaryAxis) *
		                                LightDisk::CosineVariance(dot(secondaryAxis, L) * rsqrt(max(dot(secondaryAxis, secondaryAxis), EPSILON_LENGTH_SQ)), context.lightDisk);
		const float3 specPrimary = D_KajiyaKay(TshiftPrimary, H, shininess, primaryVariance);
		const float3 specSecondary = D_KajiyaKay(TshiftSecondary, H, shininess * 0.5, secondaryVariance);
		const float3 F = BRDF::F_Schlick(HairF0(), HdotL);
		float3 specR = 0.25 * F * (specPrimary + specSecondary * scatterColor) * NdotL * saturate(VNdotV * (3.4e+38));
		float scatterFresnel1 = LightDisk::PhongCosine(-V, L, 9.0, context.lightDisk) * pow(saturate(1 - VNdotV * VNdotV), 12);
		float scatterFresnel2 = saturate(pow(abs(1 - VNdotV), 20));
		float3 specT = (scatterFresnel1 + scatterFresnel2 * scatterColor) * SharedData::hairSpecularSettings.Transmission * transmissionScale;
		dirSpecular = specR * lightColor * SharedData::hairSpecularSettings.SpecularMult;
		dirTransmission = specT * softColor * SharedData::hairSpecularSettings.SpecularMult;
	}

	void GetHairDirectLightMarschner(out float3 dirDiffuse, out float3 dirSpecular, out float3 dirTransmission, float3 T, float3 L, float3 V, float3 N, float3 VN, DirectContext context, float shininess, float shift, float transmissionScale, float3 baseColor)
	{
		dirDiffuse = 0;
		dirSpecular = 0;

		if (SharedData::hairSpecularSettings.EnableTangentShift) {
			T = ShiftTangent(T, N, shift);
		}

		float3 specular, diffuse;
		GetHairMarschnerDirect(T, L, V, shininess, baseColor, context.lightColor, context.hairShadow * context.detailedShadow, context.lightDisk, transmissionScale, specular, diffuse);
		dirTransmission = specular + diffuse;
	}

	void GetHairDirectLight(out DirectLightingOutput lightingOutput, DirectContext context, MaterialProperties material, float3x3 tbnTr)
	{
		const float3 T = normalize(context.worldNormal);
		const float3 V = normalize(context.viewDir);
		const float3 N = normalize(context.vertexNormal);
		const float3 VN = normalize(tbnTr[2]);
		const float3 L = normalize(context.lightDir);

		if (SharedData::hairSpecularSettings.HairMode == 0) {
			GetHairDirectLightScheuermann(lightingOutput.diffuse, lightingOutput.specular, lightingOutput.transmission, T, L, V, N, VN, context, material.Shininess, material.StrandShift, material.TransmissionScale, material.BaseColor);
		} else {
			GetHairDirectLightMarschner(lightingOutput.diffuse, lightingOutput.specular, lightingOutput.transmission, T, L, V, N, VN, context, material.Shininess, material.StrandShift, material.TransmissionScale, material.BaseColor);
		}
	}

	void GetHairIndirectLobeWeights(out IndirectLobeWeights lobeWeights, IndirectContext context, MaterialProperties material)
	{
		lobeWeights = (IndirectLobeWeights)0;

		float3 T = normalize(context.worldNormal);
		const float3 V = normalize(context.viewDir);
		const float3 N = normalize(context.vertexNormal);

		if (SharedData::hairSpecularSettings.HairMode == 1) {
			if (SharedData::hairSpecularSettings.EnableTangentShift) {
				T = ShiftTangent(T, N, material.StrandShift);
			}

			lobeWeights.diffuse = GetHairMarschnerIndirect(T, V, material.Shininess, material.BaseColor);
			return;
		} else {
			lobeWeights.diffuse = saturate(material.BaseColor * SharedData::hairSpecularSettings.DiffuseIndirectMult);
			float2 hairBRDF = BRDF::EnvBRDF(material.Roughness, saturate(dot(N, V)));
			float3 hairSpecularLobe = material.F0 * hairBRDF.x + hairBRDF.y;
			lobeWeights.diffuse *= (1 - hairSpecularLobe);
			lobeWeights.specular = saturate(hairSpecularLobe * SharedData::hairSpecularSettings.SpecularIndirectMult);
		}
	}
}
#endif  //__HAIR_DEPENDENCY_HLSL__
