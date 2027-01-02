#ifndef __SKIN_HLSLI__
#define __SKIN_HLSLI__

#include "Common/Color.hlsli"
#include "Common/LightingCommon.hlsli"
#include "Common/Math.hlsli"
#include "Common/SharedData.hlsli"
#include "Skin/SkinShading.hlsli"

#include "Common/DCLFObjects.hlsli"
#include "Common/NamespacedCBuffer.hlsli"
#include "Common/OrgResources.hlsli"

namespace Skin
{
	float CalculateCurvature(float3 N)
	{
		const float3 dNdx = ddx(N);
		const float3 dNdy = ddy(N);
		return length(float2(dot(dNdx, dNdx), dot(dNdy, dNdy)));
	}

#if defined(PSHADER)
#	if defined(DCLF_BINDLESS)
	// Drawcall Limit Fix: b7 is per draw, so the object's shading row names a row of a material table instead
	// (Integrations/AdvancedSkin/SkinMaterials.cpp, MaterialRow). Row 0 is the disabled profile.
	struct DCLFSkinMaterialRow
	{
		float4 MaterialFlags;
		SharedData::SkinData Profile;
		uint4 Descriptors;       // t71, t74, t72 and s15, each heap index + 1, 0 for none
		float4 WetnessOverride;  // x replaces the actor's sweat when w is 1: the editor's preview
	};
	StructuredBuffer<DCLFSkinMaterialRow> DCLFSkinMaterials : register(t38);

	// Read where used: a plain draw's object index (DCLF_PULLED) is set by its main, after statics are initialised.
	DCLFSkinMaterialRow DCLFSkinMaterial()
	{
		return DCLFSkinMaterials[DCLFShading[DCLFObjectIndex].SkinMaterial];
	}
	float4 DCLFSkinPerGeometry()
	{
		const float4 skinOverride = DCLFSkinMaterial().WetnessOverride;
		return skinOverride.w > 0.5f ? float4(skinOverride.x, 0.0f, 0.0f, 0.0f) : DCLFShading[DCLFObjectIndex].SkinPerGeometry;
	}
	float4 DCLFSkinMaterialFlags()
	{
		return DCLFSkinMaterial().MaterialFlags;
	}
	// A zero descriptor stays in the heap: every read is behind a flag or the detail switch, but a load may still be hoisted above it.
	Texture2D<float4> DCLFSkinTexture(uint a_index)
	{
		const uint descriptor = max(DCLFSkinMaterial().Descriptors[a_index], 1u) - 1u;
		Texture2D<float4> t = ResourceDescriptorHeap[NonUniformResourceIndex(descriptor)];
		return t;
	}
	SamplerState DCLFSkinDetailSampler()
	{
		const uint descriptor = max(DCLFSkinMaterial().Descriptors.w, 1u) - 1u;
		SamplerState s = SamplerDescriptorHeap[NonUniformResourceIndex(descriptor)];
		return s;
	}
#		define skinPerGeometry DCLFSkinPerGeometry()
#		define skinMaterialFlags DCLFSkinMaterialFlags()
	// Lighting.hlsl declares t71 and t74 before including this file, so its uses below become the row's views.
#		define TexSkinExtraSampler Skin::DCLFSkinTexture(0)
#		define TexSkinWetnessSampler Skin::DCLFSkinTexture(1)

	SharedData::SkinData GetSkinData()
	{
		return DCLFSkinMaterial().Profile;
	}
#	else
	// The menus' models: b7 is in the draw's latch (LightingOrgBindings.hlsli, LightingOrgDraw).
	static float4 skinPerGeometry = LightingDraw.SkinPerGeometry;
	static float4 skinMaterialFlags = LightingDraw.SkinMaterialFlags;

	SharedData::SkinData GetSkinData()
	{
		SharedData::SkinData profile;
		profile.skinParams = LightingDraw.SkinProfile[0];
		profile.skinParams2 = LightingDraw.SkinProfile[1];
		profile.skinDetailParams = LightingDraw.SkinProfile[2];
		profile.sssParams = LightingDraw.SkinProfile[3];
		profile.fuzzParams = LightingDraw.SkinProfile[4];
		profile.physicalParams = LightingDraw.SkinProfile[5];
		profile.wetParams = LightingDraw.SkinProfile[6];
		return profile;
	}
#	endif
#else
	SharedData::SkinData GetSkinData()
	{
		return SharedData::skinData;
	}
#endif
#if defined(CS_SKIN_SHADING)
#	if defined(PSHADER) && defined(DCLF_BINDLESS)
#		define TexSkinDetailNormal DCLFSkinTexture(2)
#		define DetailSampler DCLFSkinDetailSampler()
#	else
	ORG_HEADER_SRV(Texture2D<float4>, TexSkinDetailNormal, 72)
	ORG_HEADER_SAMPLER(SamplerState, DetailSampler, 15)
#	endif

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
