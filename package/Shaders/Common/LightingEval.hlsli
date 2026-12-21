#ifndef LIGHTING_EVAL_HLSLI
#define LIGHTING_EVAL_HLSLI
#include "Common/LightingCommon.hlsli"

#include "Common/BRDF.hlsli"
#include "Common/ColorManagement.hlsli"
#include "Common/LightDisk.hlsli"
#include "Common/Math.hlsli"
#if defined(TRUE_PBR) || defined(PBR_MATO)
#	include "Common/PBR.hlsli"
#elif defined(GRASS_LIGHTING)
#	include "Common/PBRMath.hlsli"
#endif
#if defined(WETNESS_EFFECTS)
#	include "WetnessEffects/WetnessEffects.hlsli"
#endif

#if defined(TRUE_PBR)
DirectContext CreateDirectLightingContext(float3 worldNormal, float3 coatWorldNormal, float3 vertexNormal, float3 viewDir, float3 coatViewDir, float3 lightDir, float3 coatLightDir, float3 lightColor, float detailedShadow, float softShadow)
#else
DirectContext CreateDirectLightingContext(float3 worldNormal, float3 vertexNormal, float3 viewDir, float3 lightDir, float3 lightColor, float detailedShadow, float softShadow)
#endif
{
	DirectContext context = (DirectContext)0;
	context.worldNormal = normalize(worldNormal);
	context.vertexNormal = normalize(vertexNormal);
	context.viewDir = normalize(viewDir);
	context.lightDir = normalize(lightDir);
	context.halfVector = normalize(context.viewDir + context.lightDir);
	context.lightColor = lightColor;
	context.detailedShadow = detailedShadow;
	context.softShadow = softShadow;
#if defined(TRUE_PBR)
	context.frontTransmissionVisibility = 1.0f;
	context.backTransmissionVisibility = 1.0f;
	context.coatWorldNormal = normalize(coatWorldNormal);
	context.coatViewDir = normalize(coatViewDir);
	context.coatLightDir = normalize(coatLightDir);
	context.coatHalfVector = normalize(context.coatViewDir + context.coatLightDir);
	[branch] if ((PBRFlags & PBR::Flags::InterlayerParallax) != 0)
	{
		context.coatLightColor = lightColor * softShadow;
	}
	else
	{
		context.coatLightColor = context.lightColor * detailedShadow;
	}
#endif
	return context;
}

IndirectContext CreateIndirectLightingContext(float3 worldNormal, float3 vertexNormal, float3 viewDir)
{
	IndirectContext context = (IndirectContext)0;
	context.worldNormal = normalize(worldNormal);
	context.vertexNormal = normalize(vertexNormal);
	context.viewDir = normalize(viewDir);
	return context;
}

float3 VanillaSpecular(DirectContext context, float shininess, bool specular, float2 uv, float2 uv_ddx, float2 uv_ddy)
{
	const float3 N = context.worldNormal;
	const float3 G = context.vertexNormal;
	float3 V = context.viewDir;
	float HdotN;
#if defined(ANISO_LIGHTING)
	const float3 AN = normalize(N * 0.5 + G);
	const float3 L = context.lightDir;
	const float3 H = context.halfVector;
	const float deviation = max(0.0, abs(dot(AN, L - H)) - sqrt(LightDisk::CosineVariance(dot(AN, L), context.lightDisk)));
	HdotN = 1 - min(1, deviation);
#else
	const float3 L = LightDisk::SpecularDirection(N, V, context.lightDir, context.lightDisk);
	const float3 H = context.lightDisk.x > 0.0 ? normalize(V + L) : context.halfVector;
	HdotN = saturate(dot(H, N));
#endif

#if defined(SPARKLE)
	float lightColorMultiplier = 0;
#else
	float lightColorMultiplier = HdotN;
#endif
	if (specular)
		lightColorMultiplier = (shininess > 0.0 ? pow(HdotN, shininess) : 1.0) * LightDisk::PowerLobeNormalization(0.25 * shininess, context.lightDisk);

#if defined(ANISO_LIGHTING)
	lightColorMultiplier *= 0.7 * LightDisk::DiffuseCosine(L.z, context.lightDisk);
#endif

#if defined(SPARKLE)
	float3 sparkleUvScale = exp2(float3(1.3, 1.6, 1.9) * log2(abs(SparkleParams.x)).xxx);

	float sparkleColor1 = TexProjDetail.SampleGrad(SampProjDetailSampler, uv * sparkleUvScale.xx, uv_ddx * sparkleUvScale.x, uv_ddy * sparkleUvScale.x).z;
	float sparkleColor2 = TexProjDetail.SampleGrad(SampProjDetailSampler, uv * sparkleUvScale.yy, uv_ddx * sparkleUvScale.y, uv_ddy * sparkleUvScale.y).z;
	float sparkleColor3 = TexProjDetail.SampleGrad(SampProjDetailSampler, uv * sparkleUvScale.zz, uv_ddx * sparkleUvScale.z, uv_ddy * sparkleUvScale.z).z;
	float sparkleColor = ProcessSparkleColor(sparkleColor1) + ProcessSparkleColor(sparkleColor2) + ProcessSparkleColor(sparkleColor3);
	float VdotN = dot(V, N);
	V += N * -(2 * VdotN);
	float sparkleMultiplier = (SparkleParams.w > 0 ? LightDisk::PhongCosine(-V, context.lightDir, SparkleParams.w, context.lightDisk) : 1.0) * (SparkleParams.z * sparkleColor);
	sparkleMultiplier = sparkleMultiplier >= 0.5 ? 1 : 0;
	lightColorMultiplier += sparkleMultiplier * HdotN;
#endif
	return lightColorMultiplier;
}

#if defined(LIGHTING) && !defined(TRUE_PBR)
float3 EvaluateSoftLighting(DirectContext context, MaterialProperties material, float NdotL)
{
	float3 lighting = 0.0;
	if (HasSoftLighting()) {
		float scatter = GetSoftLightMultiplier(NdotL);
		if (context.lightDisk.x > 0.0) {
			const float3 cosine = LightDisk::CosineSamples(NdotL, context.lightDisk);
			scatter = 0.25 * (GetSoftLightMultiplier(cosine.x) + 2.0 * GetSoftLightMultiplier(cosine.y) + GetSoftLightMultiplier(cosine.z));
		}
		lighting += scatter * material.rimSoftLightColor;
	}
	if (HasRimLighting()) {
		const float backlight = LightDisk::DiffuseCosine(-dot(context.viewDir, context.lightDir), context.lightDisk);
		lighting += GetRimLightMultiplier(context.viewDir, context.worldNormal, backlight) * material.rimSoftLightColor;
	}
	if (HasBackLighting())
		lighting += LightDisk::DiffuseCosine(-NdotL, context.lightDisk) * material.backLightColor;
	return lighting * context.lightColor * context.softShadow;
}
#endif

void EvaluateBaseLighting(DirectContext context, MaterialProperties material,
	float3x3 tbnTr, float2 uv, float2 uv_ddx, float2 uv_ddy, out DirectLightingOutput lightingOutput)
{
	lightingOutput = (DirectLightingOutput)0;
#if defined(TRUE_PBR)
	PBR::GetDirectLightInput(lightingOutput, context, material, tbnTr, uv);
#elif defined(LIGHTING)
#	if defined(CS_HAIR_SHADING)
	if (SharedData::hairSpecularSettings.Enabled) {
		Hair::GetHairDirectLight(lightingOutput, context, material, tbnTr, uv);
		return;
	}
#	endif
#	if defined(CS_SKIN_SHADING)
	if (Skin::GetSkinData().skinParams.w > 0.0f) {
		Skin::SkinDirectLightInput(lightingOutput, context, material);
		// SSS fallback for forward skin rendering
#		if !defined(DEFERRED)
		const float NdotL = dot(context.worldNormal, context.lightDir);
		lightingOutput.diffuse += EvaluateSoftLighting(context, material, NdotL);
#		endif
		return;
	}
#	endif
	const float NdotL = dot(context.worldNormal, context.lightDir);
	float3 diffuseLightColor = context.lightColor * context.detailedShadow;
	lightingOutput.diffuse = (LightDisk::DiffuseCosine(NdotL, context.lightDisk) * diffuseLightColor + EvaluateSoftLighting(context, material, NdotL)) * Color::BRDFScale;
	lightingOutput.specular = VanillaSpecular(context, material.Shininess, HasSpecular(), uv, uv_ddx, uv_ddy) * material.SpecularColor * material.Glossiness * diffuseLightColor * Color::BRDFScale;
#endif
}

void GetBaseIndirectLobeWeights(out IndirectLobeWeights lobeWeights, IndirectContext context, MaterialProperties material,
	float2 uv)
{
	lobeWeights = (IndirectLobeWeights)0;
#if defined(TRUE_PBR)
	PBR::GetIndirectLobeWeights(lobeWeights, context, material);
#else
#	if defined(CS_HAIR_SHADING)
	if (SharedData::hairSpecularSettings.Enabled) {
		Hair::GetHairIndirectLobeWeights(lobeWeights, context, material, uv);
		return;
	}
#	endif
#	if defined(CS_SKIN_SHADING)
	if (Skin::GetSkinData().skinParams.w > 0.0f) {
		Skin::SkinIndirectLobeWeights(lobeWeights, material, context);
		return;
	}
#	endif
	lobeWeights.diffuse = material.BaseColor;
#	if defined(DYNAMIC_CUBEMAPS)
	if (any(material.F0 > 0.0)) {
		const float3 N = context.worldNormal;
		const float3 V = context.viewDir;
		const float3 VN = context.vertexNormal;

		float NdotV = saturate(dot(N, V));

		float2 specularBRDF = BRDF::EnvBRDF(material.Roughness, NdotV);
		lobeWeights.specular = material.F0 * specularBRDF.x + specularBRDF.y;
	}
#	endif
#endif
}

// Paint can cover both skin and ordinary alpha-blended FaceGen overlay geometry.
// Only partial coverage needs both the underlying surface and the paint lobe.
void EvaluateLighting(DirectContext context, MaterialProperties material,
	float3x3 tbnTr, float2 uv, float2 uv_ddx, float2 uv_ddy, out DirectLightingOutput lightingOutput)
{
#if defined(CS_PAINT_SHADING)
	lightingOutput = (DirectLightingOutput)0;
	if (material.Paint.z < 1)
#endif
		EvaluateBaseLighting(context, material, tbnTr, uv, uv_ddx, uv_ddy, lightingOutput);
#if defined(CS_PAINT_SHADING)
	Skin::ApplyPaintDirect(lightingOutput, context, material);
#endif
}

void GetIndirectLobeWeights(out IndirectLobeWeights lobeWeights, IndirectContext context, MaterialProperties material, float2 uv)
{
#if defined(CS_PAINT_SHADING)
	lobeWeights = (IndirectLobeWeights)0;
	if (material.Paint.z < 1)
#endif
		GetBaseIndirectLobeWeights(lobeWeights, context, material, uv);
#if defined(CS_PAINT_SHADING)
	Skin::ApplyPaintIndirect(lobeWeights, context, material);
#endif
}

float GetEffectiveRoughness(MaterialProperties material)
{
#if defined(CS_PAINT_SHADING)
	return lerp(material.Roughness, material.Paint.x, material.Paint.z);
#else
	return material.Roughness;
#endif
}

#if defined(CS_PAINT_SHADING)
float GetSkinScatteringMask(float amount, MaterialProperties material)
{
	return amount * (1.0 - material.Paint.z);
}
#endif

void ApplyEnvironmentMask(inout IndirectLobeWeights weights, float mask)
{
	weights.specular *= mask;
#if defined(CS_PAINT_AMBIENT)
	weights.paintSpecular *= mask;
#endif
}

#if defined(CS_PAINT_AMBIENT)
float3 GetAmbientSpecular(IndirectLobeWeights weights, float3 diffuseAmbient, float3 irradiance, float skyVisibility)
{
	// The base already includes skylighting. A metal reflects the visible sky even at zero diffuse albedo.
	irradiance = ColorManagement::SceneColor::ScaleByLinear(irradiance, skyVisibility);
	return (weights.specular - weights.paintSpecular) * diffuseAmbient + weights.paintSpecular * irradiance;
}
#endif

float GetMaterialSpecularScale(MaterialProperties material, float scale)
{
#if defined(CS_PAINT_SHADING)
	// Covered pixels already applied the legacy fade to the underlying lobe.
	return material.Paint.z > 0.0 ? 1.0 : scale;
#else
	return scale;
#endif
}

#if defined(WETNESS_EFFECTS)
float GetWetnessSpecularScale(MaterialProperties material)
{
#	if defined(CS_PAINT_SHADING)
	// Water is added after paint. Only compensate when the final fade was moved into the base lobe.
	return material.Paint.z > 0.0 ? material.BaseSpecularScale : 1.0;
#	else
	return 1.0;
#	endif
}

void EvaluateWetnessLighting(float3 wetnessNormal, DirectContext context, float roughness, MaterialProperties material, inout DirectLightingOutput lightingOutput)
{
#	if defined(TRUE_PBR)
	const float3 viewDir = context.coatViewDir;
	const float3 lightDir = context.coatLightDir;
	const float3 lightColor = context.coatLightColor;
	const float specularScale = 1.0;
#	else
	const float3 viewDir = context.viewDir;
	const float3 lightDir = context.lightDir;
	const float3 lightColor = context.lightColor;
	const float specularScale = context.detailedShadow * Color::PBRLightingCompensation * Color::PBRLightingScale;
#	endif

	WetnessEffects::SurfaceWetnessState wetnessState = WetnessEffects::InitSurfaceWetnessState(wetnessNormal, roughness);

	float3 wetnessSpecular = 0;
	float3 wetnessThroughput = WetnessEffects::ApplySurfaceWetnessDirectLighting(wetnessState, viewDir, lightDir, lightColor, specularScale, lightingOutput.diffuse, lightingOutput.specular, wetnessSpecular, context.lightDisk);
#	if defined(TRUE_PBR)
	if (PBR::IsThinSurfaceMaterial(PBRFlags))
		lightingOutput.transmission *= wetnessThroughput;
#	endif
	lightingOutput.specular += wetnessSpecular * GetWetnessSpecularScale(material);
}

float3 GetWetnessIndirectLobeWeights(inout IndirectLobeWeights lobeWeights, float3 wetnessNormal, float roughness, IndirectContext context)
{
	WetnessEffects::SurfaceWetnessState wetnessState = WetnessEffects::InitSurfaceWetnessState(wetnessNormal, roughness);
	float3 wetnessReflectance = WetnessEffects::ApplySurfaceWetnessIndirectLobeWeights(lobeWeights.diffuse, lobeWeights.specular, wetnessState, context.viewDir);
#	if defined(TRUE_PBR)
	if (PBR::IsThinSurfaceMaterial(PBRFlags)) {
		lobeWeights.frontTransmission *= 1.0 - wetnessReflectance;
		lobeWeights.backTransmission *= 1.0 - wetnessReflectance;
	}
#	endif
	return wetnessReflectance;
}
#endif

#if defined(PBR_MATO)
// Reuse light attenuation, disk and shadowing. The base light color has vanilla normalization.
void AccumulateProjectedLight(inout ProjectedLayer layer, DirectContext context, float3x3 tbnTr, float2 uv)
{
	[branch] if (layer.weight > 0)
	{
		context.worldNormal = layer.normal;
		DirectContext pbrContext = context;
		pbrContext.lightColor *= Color::PBRLightingCompensation;

		DirectLightingOutput lighting;
		PBR::GetDirectLightInput(lighting, pbrContext, layer.material, tbnTr, uv);
		lighting.specular *= Color::PBRLightingScale;

#	if defined(WETNESS_EFFECTS)
		// The non-TRUE_PBR wetness evaluator compensates the film's light color itself.
		if (layer.wetRoughness < 1)
			EvaluateWetnessLighting(layer.wetNormal, context, layer.wetRoughness, layer.material, lighting);
#	endif

		layer.diffuse += lighting.diffuse;
		layer.specular += lighting.specular;
	}
}
#endif

#if defined(LIGHTING)
float3 GetAmbientLighting(float3 normal, float3 position, bool inWorld, bool inReflection)
{
	float3 ambient = Color::Ambient(max(0, mul(DirectionalAmbient, float4(normal, 1.0))));

#	if defined(IBL)
	if (SharedData::iblSettings.EnableIBL) {
		if (SharedData::iblSettings.UseStaticIBL && !inWorld && !inReflection)
			ambient = ImageBasedLighting::GetStaticDiffuseIBL(normal, SampColorSampler);
		else
			ambient = ImageBasedLighting::GetDiffuseIBL(ambient, -normal, position);
	}
#	endif

	return ambient;
}
#endif

// Only PBR materials and grass have thin surfaces.
#if defined(TRUE_PBR) || defined(GRASS_LIGHTING)
// Foliage uses its own opacity as a canopy proxy. An opacity of 1 treats occluders as opaque.
float3 GetThinSurfaceTransmissionLighting(float3 ambientColor, float3 transmissionWeight, float3 transmissionNormal,
	float3 worldPosition, float vertexAO, float skyOccluderOpacity
#	if defined(SKYLIGHTING)
	,
	sh2 skylightingSH
#	endif
)
{
#	if defined(IBL) && defined(GRASS_LIGHTING)
	if (SharedData::iblSettings.EnableIBL)
		ambientColor = ImageBasedLighting::GetDiffuseIBL(ambientColor, -transmissionNormal, worldPosition);
#	endif
	float3 transmittedAmbientColor = transmissionWeight * ambientColor;
#	if defined(SKYLIGHTING)
	// Sample the requested hemisphere so backlighting can use downward normals.
	float skylightingDiffuse = SharedData::InInterior ? 1.0f : saturate(Skylighting::EvaluateDiffuse(skylightingSH, transmissionNormal, Skylighting::GetFadeOutFactor(worldPosition)) / max(vertexAO, EPSILON_DIVISION));
	float canopyVisibility = PBR::GetFoliageSkyVisibility(skylightingDiffuse, skyOccluderOpacity);
	transmittedAmbientColor = Skylighting::ApplyAmbientOcclusion(transmittedAmbientColor, transmissionWeight, canopyVisibility);
#	endif
	return transmittedAmbientColor;
}
#endif

#endif
