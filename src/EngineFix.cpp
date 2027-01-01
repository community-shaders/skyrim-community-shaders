#include "EngineFix.h"

#include "EngineFixes/AutoDynamicResolutionFix.h"
#include "EngineFixes/BipedCopySkinFix.h"
#include "EngineFixes/BipedRootLifetimeFix.h"
#include "EngineFixes/CellFreeDeferFix.h"
#include "EngineFixes/CullQueueOverflowFix.h"
#include "EngineFixes/EffectShaderNoDecalsFix.h"
#include "EngineFixes/GrassCacheReadFix.h"
#include "EngineFixes/GrassPlacementFix.h"
#include "EngineFixes/IdleTimersLockFix.h"
#include "EngineFixes/LODBlendRingFix.h"
#include "EngineFixes/LandAttachFix.h"
#include "EngineFixes/LandscapeSeamsFix.h"
#include "EngineFixes/LateDisableFix.h"
#include "EngineFixes/LightListSearchFix.h"
#include "EngineFixes/LoadingActorMoveFix.h"
#include "EngineFixes/ReferencesMapLockFix.h"
#include "EngineFixes/RegionLightEmittanceFix.h"
#include "EngineFixes/ScaleformTargetReleaseFix.h"
#include "EngineFixes/ShaderTypeFlagFix.h"
#include "EngineFixes/ShadowLightRoomListFix.h"
#include "EngineFixes/SkinnedDecalPaletteFix.h"
#include "EngineFixes/StreamReleaseFix.h"
#include "EngineFixes/TextureDoubleReleaseFix.h"
#include "EngineFixes/WaterCurrentLifetimeFix.h"

const std::vector<EngineFix*>& EngineFix::GetOnPostPostLoadFixesList()
{
	static AutoDynamicResolutionFix autoDynamicResolutionFix;
	static BipedCopySkinFix bipedCopySkinFix;
	static BipedRootLifetimeFix bipedRootLifetimeFix;
	static CellFreeDeferFix cellFreeDeferFix;
	static CullQueueOverflowFix cullQueueOverflowFix;
	static EffectShaderNoDecalsFix effectShaderNoDecalsFix;
	static GrassCacheReadFix grassCacheReadFix;
	static GrassPlacementFix grassPlacementFix;
	static IdleTimersLockFix idleTimersLockFix;
	static LandAttachFix landAttachFix;
	static LateDisableFix lateDisableFix;
	static LightListSearchFix lightListSearchFix;
	static LoadingActorMoveFix loadingActorMoveFix;
	static ReferencesMapLockFix referencesMapLockFix;
	static RegionLightEmittanceFix regionLightEmittanceFix;
	static ScaleformTargetReleaseFix scaleformTargetReleaseFix;
	static ShaderTypeFlagFix shaderTypeFlagFix;
	static ShadowLightRoomListFix shadowLightRoomListFix;
	static SkinnedDecalPaletteFix skinnedDecalPaletteFix;
	static StreamReleaseFix streamReleaseFix;
	static TextureDoubleReleaseFix textureDoubleReleaseFix;
	static WaterCurrentLifetimeFix waterCurrentLifetimeFix;

	static std::vector<EngineFix*> fixes = {
		&autoDynamicResolutionFix,
		&bipedCopySkinFix,
		&bipedRootLifetimeFix,
		&cellFreeDeferFix,
		&cullQueueOverflowFix,
		&effectShaderNoDecalsFix,
		&grassCacheReadFix,
		&grassPlacementFix,
		&idleTimersLockFix,
		&LandscapeSeamsFix::GetInstance(),
		&LODBlendRingFix::GetInstance(),
		&landAttachFix,
		&lateDisableFix,
		&lightListSearchFix,
		&loadingActorMoveFix,
		&referencesMapLockFix,
		&regionLightEmittanceFix,
		&scaleformTargetReleaseFix,
		&shaderTypeFlagFix,
		&shadowLightRoomListFix,
		&skinnedDecalPaletteFix,
		&streamReleaseFix,
		&textureDoubleReleaseFix,
		&waterCurrentLifetimeFix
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
		switch (fix->Install()) {
		case Result::Applied:
			logger::info("[Engine Fixes] Installed {}", fix->GetName());
			break;
		case Result::NotNeeded:
			logger::info("[Engine Fixes] {} is not needed here", fix->GetName());
			break;
		case Result::Refused:
			break;
		}
	}
}

EngineFix::Result EngineFix::Refuse(std::string_view a_reason)
{
	logger::warn("[Engine Fixes] {} not applied: {}", GetName(), a_reason);
	return Result::Refused;
}

void EngineFix::InstallOnPostPostLoadFixes()
{
	InstallFixes(GetOnPostPostLoadFixesList());
}

void EngineFix::InstallOnDataLoadedFixes()
{
	InstallFixes(GetOnDataLoadedFixesList());
}
