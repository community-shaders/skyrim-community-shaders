#ifndef __SKIN_HLSLI__
#define __SKIN_HLSLI__

#include "Common/Color.hlsli"
#include "Common/LightingCommon.hlsli"
#include "Common/Math.hlsli"
#include "Common/SharedData.hlsli"
#include "Skin/SkinShading.hlsli"

namespace Skin
{
	float CalculateCurvature(float3 N)
	{
		const float3 dNdx = ddx(N);
		const float3 dNdy = ddy(N);
		return length(float2(dot(dNdx, dNdx), dot(dNdy, dNdy)));
	}

#if defined(PSHADER)
	cbuffer SkinPerGeometry : register(b7)
	{
		float4 skinPerGeometry;
		float4 skinMaterialFlags;
		SharedData::SkinData skinPerGeometryProfile;
	};

	SharedData::SkinData GetSkinData()
	{
		return skinPerGeometryProfile;
	}
#else
	SharedData::SkinData GetSkinData()
	{
		return SharedData::skinData;
	}
#endif
#if defined(CS_SKIN_SHADING)
	Texture2D<float4> TexSkinDetailNormal : register(t72);
	SamplerState DetailSampler : register(s15);

	Lobes GetLobes(MaterialProperties material)
	{
		Lobes lobes;
		lobes.Roughness = material.Roughness;
		lobes.RoughnessSecondary = material.RoughnessSecondary;
		lobes.SecondarySpecIntensity = material.SecondarySpecIntensity;
		lobes.F0 = material.F0;
		lobes.SpecularEnergyCompensation = material.DirectSpecularEnergyCompensation;
		lobes.FuzzWeight = material.FuzzWeight;
		lobes.FuzzRoughness = material.FuzzRoughness;
		lobes.FuzzColor = material.FuzzColor;
		return lobes;
	}

	void SkinDirectLightInput(
		out DirectLightingOutput lightingOutput,
		DirectContext context,
		MaterialProperties material)
	{
		lightingOutput = (DirectLightingOutput)0;
		context.lightColor *= Color::PBRLightingCompensation * context.detailedShadow;

		DirectLight(GetLobes(material), context.worldNormal, context.viewDir, context.lightDir, context.halfVector, context.lightColor, context.lightDisk, lightingOutput.diffuse, lightingOutput.specular);

		SharedData::SkinData skinData = GetSkinData();
		float3 sssTransmittance = SSSSTransmittance(
									  0.0f,
									  max(skinData.sssParams.y, 1e-4f),
									  dot(context.worldNormal, context.lightDir),
									  material.Thickness,
									  context.lightDisk) *
		                          skinData.sssParams.x * skinData.sssParams.w;
		lightingOutput.transmission = min(sssTransmittance * context.lightColor * context.softShadow * material.BaseColor, context.lightColor);
	}

	void SkinIndirectLobeWeights(
		out IndirectLobeWeights lobeWeights,
		MaterialProperties material,
		IndirectContext context)
	{
		lobeWeights = (IndirectLobeWeights)0;

		const float3 N = context.worldNormal;
		const float3 V = context.viewDir;

		float3 R = reflect(-V, N);
		float horizon = min(1.0 + dot(R, context.vertexNormal), 1.0);
		horizon *= horizon;

		IndirectLight(GetLobes(material), material.BaseColor, material.AO, saturate(dot(N, V)), horizon, lobeWeights.diffuse, lobeWeights.specular);
	}
#endif

	float2 GetWetness(float z, float3 modelNormal)
	{
#if defined(SKIN)
		static const bool sheltersUpward = false;
#else
		static const bool sheltersUpward = true;
#endif
		return GetWetness(skinPerGeometry, z, modelNormal, sheltersUpward);
	}
}

#endif  // __SKIN_HLSLI__
