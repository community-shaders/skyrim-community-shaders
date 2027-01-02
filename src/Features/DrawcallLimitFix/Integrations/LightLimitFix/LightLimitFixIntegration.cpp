#include "Features/DrawcallLimitFix/Integrations/IntegrationList.h"
#include "Features/DrawcallLimitFix/Integrations/LightLimitFix/ParticleLightSprites.h"
#include "SceneRenderer/Extensions/AncestorValues.h"
#include "SceneRenderer/Extensions/ClassifyInputs.h"
#include "SceneRenderer/Extensions/FrameBindings.h"
#include "SceneRenderer/Extensions/IntegrationStatus.h"

#include "Features/LightLimitFix.h"
#include "Features/LightLimitFix/LightCulling.h"
#include "Features/LightLimitFix/LocalShadowsPasses.h"

#include <Render/Runtime/NullViews.h>

namespace DCLF::Integrations::LightLimitFix
{
	namespace
	{
		bool Loaded()
		{
			return globals::features::lightLimitFix.loaded;
		}

		template <const std::string_view& Id>
		std::string_view CullingId()
		{
			return LightCulling::Get().IsActive() ? Id : std::string_view{};
		}

		template <const std::string_view& Id>
		std::string_view LocalShadowsId()
		{
			const auto& lightFix = globals::features::lightLimitFix;
			return lightFix.loaded && lightFix.IsLocalShadowCacheActive() ? Id : std::string_view{};
		}

		void Install(Api::InstallContext& a_context)
		{
			a_context.RegisterClassifyInput({ .input = Api::ClassifyInput::LightLimitFix, .sample = &Loaded });
			// The clusters are the main camera's, so the reflection's faces read null.
			a_context.RegisterFrameTexture({ .name = "light limit fix lights", .textureRegister = 35, .graphResources = { LightCulling::kLightsId }, .graphId = &CullingId<LightCulling::kLightsId>, .declared = org::runtime::NullViewKind::StructuredBuffer });
			a_context.RegisterFrameTexture({ .name = "light limit fix light index list", .textureRegister = 36, .graphResources = { LightCulling::kLightIndexListId }, .graphId = &CullingId<LightCulling::kLightIndexListId>, .declared = org::runtime::NullViewKind::StructuredBuffer });
			a_context.RegisterFrameTexture({ .name = "light limit fix light grid", .textureRegister = 37, .graphResources = { LightCulling::kLightGridId }, .graphId = &CullingId<LightCulling::kLightGridId>, .declared = org::runtime::NullViewKind::StructuredBuffer });
			// EarlyPrepass updates the local shadow cache after the reflection's faces, which read null.
			a_context.RegisterFrameTexture({ .name = "light limit fix local shadow data", .textureRegister = 102, .graphResources = { LocalShadowsPasses::kDataId }, .graphId = &LocalShadowsId<LocalShadowsPasses::kDataId>, .declared = org::runtime::NullViewKind::StructuredBuffer });
			a_context.RegisterFrameTexture({ .name = "light limit fix local shadow maps", .textureRegister = 103, .graphResources = { LocalShadowsPasses::kCacheId }, .graphId = &LocalShadowsId<LocalShadowsPasses::kCacheId>, .declared = org::runtime::NullViewKind::Texture2DArray });
			ParticleSprites::Install(a_context);
			a_context.DeclarePerDrawBuffer({ .name = "StrictLightData", .stage = Api::ShaderStage::Pixel, .constantRegister = 3 });
		}
	}

	Api::Feature Integration()
	{
		return { .name = "light limit fix", .install = &Install, .status = [] { return FeatureStatus(globals::features::lightLimitFix); } };
	}
}

namespace SceneRenderer::Api
{
	bool AncestorValueOn() { return Extensions::ClassifyInputOn(ClassifyInput::LightLimitFix); }

	// The classes Light Limit Fix's GetParentRoomNode looks for.
	bool IsAncestorKey(const void* a_rtti)
	{
		static const REL::Relocation<const RE::NiRTTI*> room{ RE::NiRTTI_BSMultiBoundRoom };
		static const REL::Relocation<const RE::NiRTTI*> portal{ RE::NiRTTI_BSPortalSharedNode };
		return a_rtti == room.get() || a_rtti == portal.get();
	}

	std::uint64_t AncestorMapGeneration() { return globals::features::lightLimitFix.GetRoomMapGeneration(); }

	// A copy, since Light Limit Fix swaps its map on the render thread at its own point.
	void FillAncestorMap(AncestorMapSink& a_map)
	{
		const auto& lightFix = globals::features::lightLimitFix;
		a_map.Reserve(lightFix.roomNodes.size());
		for (const auto& [node, index] : lightFix.roomNodes)
			a_map.Put(node, index);
	}
}
