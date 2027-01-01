// Compile-time checks of the constants the features, Core and the shaders have to agree on. tools/check-shader-constants.py compares the
// shaders' copies, and the install finds the clashes between features' registrations (SceneRenderer/Extensions/Registry.cpp).

#include "Features/DrawcallLimitFix/Features/Decals/Decals.h"
#include "Features/DrawcallLimitFix/Features/Reflection/Reflection.h"
#include "Features/DrawcallLimitFix/Features/TreeWind/TreeWind.h"
#include "Features/DrawcallLimitFix/Features/TreeWind/TreeWindScene.h"
#include "Features/DrawcallLimitFix/Features/Water/Scene/WaterScene.h"
#include "Features/DrawcallLimitFix/Integrations/AdvancedSkin/AdvancedSkin.h"
#include "Features/DrawcallLimitFix/Integrations/ExtendedMaterials/ExtendedMaterials.h"
#include "Features/DrawcallLimitFix/Integrations/SubsurfaceScattering/SubsurfaceScattering.h"
#include "Features/DrawcallLimitFix/Integrations/TerrainBlending/TerrainBlending.h"
#include "Features/DrawcallLimitFix/Integrations/TerrainHelper/TerrainHelper.h"
#include "Features/DrawcallLimitFix/Integrations/TerrainVariation/TerrainVariation.h"
#include "Features/DrawcallLimitFix/Integrations/TruePBR/TruePBRIntegration.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/Extensions/DeferredRanges.h"
#include "SceneRenderer/Gpu/Pipelines/PulledSource.h"
#include "SceneRenderer/Render/Epochs/ViewEpoch.h"
#include "SceneRenderer/Render/Resources/GpuLayouts.h"
#include "SceneRenderer/Scene/Model/Records.h"
#include "SceneRenderer/Scene/Model/SceneSet.h"
#include "SceneRenderer/Shading/ConstantEvaluator.h"
#include "SceneRenderer/Shading/LightingConstants.h"

#include <cstddef>
#include <cstdint>
#include <span>

namespace DCLF::Features
{
	namespace
	{
		// DCLFMaterialTextureIndex (DCLFObjects.hlsli) reads t80 and up as slots 0 on. Core gives the contributors' registers their slots in
		// ascending order, so together they must be t80 on without a gap.
		constexpr bool FeatureTextureSlotsDecoded()
		{
			std::uint32_t next = PulledSource::kFirstFeatureTexture;
			for (const auto registers : { std::span<const std::uint32_t>(Integrations::TruePBR::kTextureRegisters), std::span<const std::uint32_t>(Integrations::TerrainHelper::kTextureRegisters) })
				for (const std::uint32_t r : registers)
					if (r != next++)
						return false;
			return true;
		}
	}

	static_assert(FeatureTextureSlotsDecoded(), "the feature texture registers, ascending, are not DCLFMaterialTextureIndex's slots (t80 on)");
	// The install doesn't compare object flags across the kinds of features that own them. With one owner per bit, the sum is the mask.
	static_assert(Integrations::SubsurfaceScattering::kObjectBeastRace + TreeWind::kObjectTreeAnim + kObjectFadeTest + kObjectHeightTest == kFeatureObjectFlags,
		"a feature's object flag is Core's (outside kFeatureObjectFlags) or another feature's, or kFeatureObjectFlags holds a bit no feature declares");
	// A refraction draw never carries these two features' record bits, so it reuses them.
	static_assert(Integrations::TerrainVariation::kRecordMeshVariation == kRecordRefractionFalloff,
		"Terrain Variation's record bit is not the one that only a refraction draw's record shares");
	static_assert(Integrations::ExtendedMaterials::kRecordNoGroundBlend == kRecordRefractionClamp,
		"Extended Materials' record bit is not the one that only a refraction draw's record shares");
	static_assert(Integrations::AdvancedSkin::kSkinPerGeometryRegister == 7, "a per-draw buffer's register is not its HLSL's");
	static_assert(offsetof(BindlessObject, ancestorValue) == 0, "Light Limit Fix's room index is not DCLFObjectRecord's first word");
	static_assert((Draws::kViewWater & Draws::kColourViewBits) && !(Draws::kViewWater & Draws::kDepthViewBits),
		"the colour segment does not cull kViewWater, or the depth segment does");
	static_assert(Draws::kDeferredRanges == Api::kDeferredRanges && Draws::DeferredMapHeaderWord(0) == 4,
		"the deferred ranges are not the Api's, or their sections are not at BuildDrawsCS's kDeferredSection");
	static_assert(Reflection::kFaces <= Draws::kMaxViewFaces, "the reflection's faces are past Core's kMaxViewFaces");
	static_assert(sizeof(BindlessObject) == 64 && sizeof(BindlessShading) == 128, "an object row is not DCLFObjects.hlsli's size");
	static_assert(sizeof(BindlessObject::featureBlock) == Api::kShadingBlockWords * 4 && sizeof(BindlessShading::featureBlock) == Api::kShadingBlockWords * 4,
		"the feature block is not Api::kShadingBlockWords");
	static_assert(offsetof(BindlessObject, featureBlock) == TreeWind::kRecordBlockWord * 4, "TreeWind's record block word is not DCLFTreeParams");
	static_assert(offsetof(BindlessShading, featureBlock) == TreeWind::kShadingBlockWord * 4, "TreeWind's shading block word is not DCLFShadingTreeParams");
	// DCLFWindTimers.zw must sit inside the record block.
	static_assert(TreeWind::kTreeRecordWord >= TreeWind::kRecordBlockWord && TreeWind::kTreeRecordWord + 2 <= TreeWind::kRecordBlockWord + Api::kShadingBlockWords,
		"TreeWind's record word is outside the record's feature block");
	static_assert(TreeWind::kTreeRecordWord == TreeWind::kRecordBlockWord + TreeWind::kBlockWindTimers + 2, "TreeWind's record word is not DCLFWindTimers.z");
	// The water row's reference and tag sit in DCLFTreeParams.xy, inside the record block and clear of the tree's words.
	static_assert(Water::WaterScene::kWaterRecordWord >= TreeWind::kRecordBlockWord &&
					  Water::WaterScene::kWaterRecordWord + 2 <= TreeWind::kRecordBlockWord + Api::kShadingBlockWords,
		"the water row's record words are outside the record's feature block");
	// The tree LOD wind reference is DCLFTreeParams.z, which DCLFTreeLodWindStartOf reads.
	static_assert(TreeWind::kLodRecordWord == TreeWind::kRecordBlockWord + 2, "the tree LOD wind record word is not DCLFTreeParams.z");
	// Each family's reference is two words. The install doesn't compare them.
	static_assert(Water::WaterScene::kWaterRecordWord + 2 <= TreeWind::kLodRecordWord && TreeWind::kLodRecordWord + 2 <= TreeWind::kTreeRecordWord,
		"two table families' record words overlap");
	static_assert(Draws::kMainRangeSlotCount == static_cast<std::uint32_t>(Api::MainRangeSlot::Count) && Draws::kDecalGroups == Api::kFixedMainRanges,
		"Api::MainRangeSlot is not GpuLayouts.h's range slots");
	static_assert(static_cast<std::uint32_t>(Api::MainRangeSlot::Appended0) == Draws::kDecalGroups, "the terrain groups' slots do not follow the decal groups'");
	// Group bits count from 1, since 0 is no group: decal group g draws in slot Fixed(g - 1), terrain group g in Appended(g - 1).
	constexpr auto slotOfGroup = [](std::uint32_t a_group) { return a_group - 1; };
	static_assert(static_cast<std::uint32_t>(Decals::kOpaqueRange) == slotOfGroup(1) && static_cast<std::uint32_t>(Decals::kBlendedRange) == slotOfGroup(2) &&
					  static_cast<std::uint32_t>(Decals::kLayerRange) == slotOfGroup(3),
		"Decals' range slots are not its groups' (ObjectDecalGroup - 1)");
	static_assert(static_cast<std::uint32_t>(Integrations::TerrainBlending::kTerrainRange) == static_cast<std::uint32_t>(Api::MainRangeSlot::Appended0) + slotOfGroup(1) &&
					  static_cast<std::uint32_t>(Integrations::TerrainBlending::kNoBlendRange) == static_cast<std::uint32_t>(Api::MainRangeSlot::Appended0) + slotOfGroup(2),
		"Terrain Blending's range slots are not its terrain groups' (Appended0 + group - 1)");
}
