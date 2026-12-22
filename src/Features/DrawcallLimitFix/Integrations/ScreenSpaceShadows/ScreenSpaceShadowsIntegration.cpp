// Screen Space Shadows: its shadow texture and its local lights' contact shadows, frame textures on its graph path.

#include "Features/DrawcallLimitFix/Integrations/ScreenSpaceShadows/ScreenSpaceShadows.h"
#include "SceneRenderer/Extensions/IntegrationStatus.h"

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "Features/ScreenSpaceShadows.h"
#include "Features/ScreenSpaceShadows/ORGLocalContactShadows.h"
#include "Features/ScreenSpaceShadows/ORGScreenSpaceShadows.h"

namespace DCLF::Integrations::ScreenSpaceShadows
{
	namespace
	{
		std::string_view LocalContactId()
		{
			return ORGLocalContactShadows::Get().IsActive() ? ORGLocalContactShadows::kTextureId : std::string_view{};
		}

		// t45 has no view of its own. The colour commit reads the captured view and the faces null.
		// On the ORG path the Prepass binds the graph texture's export, so the commit reads it ordered after the raymarch.
		void Install(Api::InstallContext& a_context)
		{
			a_context.RegisterFrameTexture({ .name = "screen space shadows", .textureRegister = kShadowTextureRegister,
				.graphResources = { ORGScreenSpaceShadows::kShadowTextureId } });
			// Traced in the drawn view's depth, so the faces, which are other views, read null.
			a_context.RegisterFrameTexture({ .name = "local contact shadows", .textureRegister = kLocalContactRegister, .graphResources = { ORGLocalContactShadows::kTextureId }, .graphId = &LocalContactId });
		}
	}

	Api::Feature Integration()
	{
		return { .name = "screen space shadows", .install = &Install, .status = [] { return FeatureStatus(globals::features::screenSpaceShadows); } };
	}
}
