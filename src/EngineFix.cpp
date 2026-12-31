#include "EngineFix.h"

#include "EngineFixes/CullQueueOverflowFix.h"
#include "EngineFixes/EffectShaderNoDecalsFix.h"
#include "EngineFixes/EmptyOverlayCullFix.h"
#include "EngineFixes/LODBlendRingFix.h"
#include "EngineFixes/LandscapeSeamsFix.h"
#include "EngineFixes/LightListSearchFix.h"
#include "EngineFixes/RegionLightEmittanceFix.h"
#include "EngineFixes/ShadowCascadeStabilityFix.h"
#include "EngineFixes/ShadowCasterFlagFix.h"
#include "EngineFixes/ShadowLightRoomListFix.h"
#include "EngineFixes/ShadowmapCascadeCullingFix.h"
#include "EngineFixes/ShadowmapCascadeRasterizerFix.h"
#include "EngineFixes/SunOcclusionPollFix.h"
#include "EngineFixes/SunShadowMaskFix.h"
#include "EngineFixes/TextureDoubleReleaseFix.h"
#include "EngineFixes/WaterReflectionCubemapFix.h"

const std::vector<EngineFix*>& EngineFix::GetOnPostPostLoadFixesList()
{
	static CullQueueOverflowFix cullQueueOverflowFix;
	static EffectShaderNoDecalsFix effectShaderNoDecalsFix;
	static EmptyOverlayCullFix emptyOverlayCullFix;
	static LightListSearchFix lightListSearchFix;
	static RegionLightEmittanceFix regionLightEmittanceFix;
	static ShadowCascadeStabilityFix shadowCascadeStabilityFix;
	static ShadowCasterFlagFix shadowCasterFlagFix;
	static ShadowLightRoomListFix shadowLightRoomListFix;
	static ShadowmapCascadeCullingFix shadowmapCascadeCullingFix;
	static ShadowmapRasterizerFix shadowmapRasterizerFix;
	static SunShadowMaskFix sunShadowMaskFix;
	static SunOcclusionPollFix sunOcclusionPollFix;
	static TextureDoubleReleaseFix textureDoubleReleaseFix;
	static WaterReflectionCubemapFix waterReflectionCubemapFix;

	static std::vector<EngineFix*> fixes = {
		&cullQueueOverflowFix,
		&effectShaderNoDecalsFix,
		&emptyOverlayCullFix,
		&LandscapeSeamsFix::GetInstance(),
		&LODBlendRingFix::GetInstance(),
		&lightListSearchFix,
		&regionLightEmittanceFix,
		&shadowCascadeStabilityFix,
		&shadowCasterFlagFix,
		&shadowLightRoomListFix,
		&shadowmapCascadeCullingFix,
		&shadowmapRasterizerFix,
		&sunShadowMaskFix,
		&sunOcclusionPollFix,
		&textureDoubleReleaseFix,
		&waterReflectionCubemapFix
	};

	return fixes;
}

const std::vector<EngineFix*>& EngineFix::GetOnDataLoadedFixesList()
{
	static std::vector<EngineFix*> fixes = {};

	return fixes;
}

void EngineFix::InstallFixes(const std::vector<EngineFix*>& fixes)
{
	for (const auto fix : fixes) {
		fix->Install();
		logger::info("[Engine Fixes] Installed {}", fix->GetName());
	}
}

void EngineFix::InstallOnPostPostLoadFixes()
{
	InstallFixes(GetOnPostPostLoadFixesList());
}

void EngineFix::InstallOnDataLoadedFixes()
{
	InstallFixes(GetOnDataLoadedFixesList());
}

void EngineFix::GenerateAllShaderPermutations(RE::BSShader* a_shader)
{
	for (const auto fix : GetOnPostPostLoadFixesList())
		fix->GenerateShaderPermutations(a_shader);
}
