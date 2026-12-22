#ifndef LIGHTING_COMMON_HLSLI
#define LIGHTING_COMMON_HLSLI

#if defined(SKIN) && defined(CS_SKIN) && !defined(TRUE_PBR)
#	define CS_SKIN_SHADING
#	if defined(CS_SKIN_PAINT)
#		define CS_PAINT_SHADING
#		if !defined(DEFERRED) && !defined(DYNAMIC_CUBEMAPS)
#			define CS_PAINT_AMBIENT
#		endif
#	endif
#endif

#if defined(HAIR) && defined(CS_HAIR) && !defined(TRUE_PBR)
#	define CS_HAIR_SHADING
#endif

struct DirectContext
{
	float3 worldNormal;
	float3 vertexNormal;
	float3 viewDir;
	float3 lightDir;
	float3 halfVector;
	float3 lightColor;
	float detailedShadow;
	float softShadow;
	float2 lightDisk;
#if defined(TRUE_PBR)
	float frontTransmissionVisibility;
	float backTransmissionVisibility;
	float3 coatWorldNormal;
	float3 coatViewDir;
	float3 coatLightDir;
	float3 coatHalfVector;
	float3 coatLightColor;
#elif defined(CS_HAIR_SHADING)
	float hairShadow;
#endif
};

struct IndirectContext
{
	float3 worldNormal;
	float3 vertexNormal;
	float3 viewDir;
};

struct DirectLightingOutput
{
	float3 diffuse;
	float3 specular;
	float3 transmission;
#if defined(TRUE_PBR)
	float3 coatDiffuse;
#endif
};

struct IndirectLobeWeights
{
#if defined(CS_PAINT_AMBIENT)
	float3 paintSpecular;
#endif
	float3 diffuse;
	float3 specular;
#if defined(TRUE_PBR)
	float3 frontTransmission;
	float3 backTransmission;
#endif
};

#if defined(TRUE_PBR) || defined(PBR_MATO)
#	include "Common/PBRMath.hlsli"
#	if defined(GLINT)
#		include "Common/Glints/Glints2023.hlsli"
#	else
namespace Glints
{
	typedef float GlintCachedVars;
}
#	endif
#endif

struct MaterialProperties
{
	float3 BaseColor;
#if defined(TRUE_PBR) || defined(PBR_MATO) || defined(CS_SKIN_SHADING)
	float3 DirectSpecularEnergyCompensation;
#endif
#if !defined(TRUE_PBR)
	float Shininess;
	float Glossiness;
	float3 SpecularColor;
	float3 rimSoftLightColor;
	float3 backLightColor;
	float Roughness;
	float3 F0;
	// The PBR evaluators read AO, so every layout has it; Lighting.hlsl defaults it to 1.
	float AO;
#	if defined(CS_SKIN_SHADING)
#		if defined(CS_PAINT_SHADING)
	float3 Paint;  // roughness, metallic, coverage
	float3 PaintF0;
	float BaseSpecularScale;
#		endif
	float RoughnessSecondary;
	float SecondarySpecIntensity;
	float Curvature;
	float Thickness;
	float3 SubsurfaceColor;
	float FuzzRoughness;
	float3 FuzzColor;
	float FuzzWeight;
#	endif
#else
	float Roughness;
	float Metallic;
	float AO;
	float3 F0;
	float3 SubsurfaceColor;
	float Thickness;
	float SubsurfaceBalance;
	float ThinSurfaceSpecularWeight;
	float3 CoatColor;
	float CoatStrength;
	float CoatRoughness;
	float3 CoatF0;
	float3 FuzzColor;
	float FuzzWeight;
	float FuzzRoughness;
#endif
#if defined(TRUE_PBR) || defined(PBR_MATO)
	float GlintScreenSpaceScale;
	float GlintLogMicrofacetDensity;
	float GlintMicrofacetRoughness;
	float GlintDensityRandomization;
	Glints::GlintCachedVars GlintCache;
	float Noise;
#endif
#if defined(TRUE_PBR)
	PBR::FuzzLayer Fuzz;
#endif
};

#if defined(PBR_MATO)
struct ProjectedLayer
{
	MaterialProperties material;
	float3 normal;
	float weight;
	float3 diffuse;
	float3 specular;
#	if defined(WETNESS_EFFECTS)
	float3 wetNormal;
	float wetRoughness;
#	endif
};
#endif

float ShininessToRoughness(float shininess)
{
	return pow(abs(2.0 / (shininess + 2.0)), 0.25);
}
#endif
