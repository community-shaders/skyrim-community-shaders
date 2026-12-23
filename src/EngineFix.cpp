#include "EngineFix.h"

#include "EngineFixes/AutoDynamicResolutionFix.h"
#include "EngineFixes/BipedRootLifetimeFix.h"
#include "EngineFixes/CellFreeDeferFix.h"
#include "EngineFixes/EffectShaderNoDecalsFix.h"
#include "EngineFixes/EmptyOverlayCullFix.h"
#include "EngineFixes/GrassCacheReadFix.h"
#include "EngineFixes/LandAttachLockFix.h"
#include "EngineFixes/LandQuadBuildFix.h"
#include "EngineFixes/LandscapeSeamsFix.h"
#include "EngineFixes/LateDisableFix.h"
#include "EngineFixes/LightListSearchFix.h"
#include "EngineFixes/LoadingActorMoveFix.h"
#include "EngineFixes/ReferencesMapLockFix.h"
#include "EngineFixes/RegionLightEmittanceFix.h"
#include "EngineFixes/ScaleformTargetReleaseFix.h"
#include "EngineFixes/ShaderTypeFlagFix.h"
#include "EngineFixes/ShadowCascadeCacheFix.h"
#include "EngineFixes/ShadowCasterFlagFix.h"
#include "EngineFixes/ShadowmapCascadeCullingFix.h"
#include "EngineFixes/ShadowmapCascadeRasterizerFix.h"
#include "EngineFixes/StreamReleaseFix.h"
#include "EngineFixes/SunOcclusionPollFix.h"
#include "EngineFixes/SunShadowMaskFix.h"
#include "EngineFixes/TextureDoubleReleaseFix.h"
#include "EngineFixes/WaterCurrentLifetimeFix.h"
#include "EngineFixes/WaterReflectionCubemapFix.h"

const std::vector<EngineFix*>& EngineFix::GetOnPostPostLoadFixesList()
{
	static AutoDynamicResolutionFix autoDynamicResolutionFix;
	static BipedRootLifetimeFix bipedRootLifetimeFix;
	static CellFreeDeferFix cellFreeDeferFix;
	static EffectShaderNoDecalsFix effectShaderNoDecalsFix;
	static EmptyOverlayCullFix emptyOverlayCullFix;
	static GrassCacheReadFix grassCacheReadFix;
	static LandAttachLockFix landAttachLockFix;
	static LandQuadBuildFix landQuadBuildFix;
	static LateDisableFix lateDisableFix;
	static LightListSearchFix lightListSearchFix;
	static LoadingActorMoveFix loadingActorMoveFix;
	static ReferencesMapLockFix referencesMapLockFix;
	static RegionLightEmittanceFix regionLightEmittanceFix;
	static ScaleformTargetReleaseFix scaleformTargetReleaseFix;
	static ShaderTypeFlagFix shaderTypeFlagFix;
	static ShadowCascadeCacheFix shadowCascadeCacheFix;
	static ShadowCasterFlagFix shadowCasterFlagFix;
	static ShadowmapCascadeCullingFix shadowmapCascadeCullingFix;
	static ShadowmapRasterizerFix shadowmapRasterizerFix;
	static StreamReleaseFix streamReleaseFix;
	static SunShadowMaskFix sunShadowMaskFix;
	static SunOcclusionPollFix sunOcclusionPollFix;
	static TextureDoubleReleaseFix textureDoubleReleaseFix;
	static WaterCurrentLifetimeFix waterCurrentLifetimeFix;
	static WaterReflectionCubemapFix waterReflectionCubemapFix;

	static std::vector<EngineFix*> fixes = {
		&autoDynamicResolutionFix,
		&bipedRootLifetimeFix,
		&cellFreeDeferFix,
		&effectShaderNoDecalsFix,
		&emptyOverlayCullFix,
		&grassCacheReadFix,
		&LandscapeSeamsFix::GetInstance(),
		&landAttachLockFix,
		&landQuadBuildFix,
		&lateDisableFix,
		&lightListSearchFix,
		&loadingActorMoveFix,
		&referencesMapLockFix,
		&regionLightEmittanceFix,
		&scaleformTargetReleaseFix,
		&shaderTypeFlagFix,
		&shadowCascadeCacheFix,
		&shadowCasterFlagFix,
		&shadowmapCascadeCullingFix,
		&shadowmapRasterizerFix,
		&streamReleaseFix,
		&sunShadowMaskFix,
		&sunOcclusionPollFix,
		&textureDoubleReleaseFix,
		&waterCurrentLifetimeFix,
		&waterReflectionCubemapFix
	};

	return fixes;
}

const std::vector<EngineFix*>& EngineFix::GetOnDataLoadedFixesList()
{
	static AutoDynamicResolutionIniFix autoDynamicResolutionIniFix;

	static std::vector<EngineFix*> fixes = {
		&autoDynamicResolutionIniFix
	};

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
