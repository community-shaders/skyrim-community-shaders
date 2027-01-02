#include "Features/DrawcallLimitFix/Integrations/IntegrationList.h"
#include "SceneRenderer/Extensions/IntegrationStatus.h"

#include "Features/ScreenSpaceShadows.h"
#include "Features/ScreenSpaceShadows/LocalContactShadows.h"
#include "Features/ScreenSpaceShadows/ScreenSpaceShadowsPasses.h"

namespace DCLF::Integrations::ScreenSpaceShadows
{
	namespace
	{
		std::string_view LocalContactId()
		{
			return LocalContactShadows::Get().IsActive() ? LocalContactShadows::kTextureId : std::string_view{};
		}

		std::string_view ShadowTextureId()
		{
			return ScreenSpaceShadowsPasses::Get().IsActive() ? ScreenSpaceShadowsPasses::kShadowTextureId : std::string_view{};
		}

		// Both are traced in the drawn view's depth, so the reflection's faces read null.
		void Install(Api::InstallContext& a_context)
		{
			a_context.RegisterFrameTexture({ .name = "screen space shadows", .textureRegister = 45, .graphResources = { ScreenSpaceShadowsPasses::kShadowTextureId }, .graphId = &ShadowTextureId });
			a_context.RegisterFrameTexture({ .name = "local contact shadows", .textureRegister = 21, .graphResources = { LocalContactShadows::kTextureId }, .graphId = &LocalContactId });
		}
	}

	Api::Feature Integration()
	{
		return { .name = "screen space shadows", .install = &Install, .status = [] { return FeatureStatus(globals::features::screenSpaceShadows); } };
	}
}
