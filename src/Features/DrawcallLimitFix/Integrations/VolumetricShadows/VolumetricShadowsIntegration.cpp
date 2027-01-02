#include "Features/DrawcallLimitFix/Integrations/IntegrationList.h"
#include "SceneRenderer/Extensions/IntegrationStatus.h"

#include "Deferred.h"
#include "Features/VolumetricShadows.h"
#include "Features/VolumetricShadows/VolumetricShadowsPasses.h"

namespace DCLF::Integrations::VolumetricShadows
{
	namespace
	{
		// The copy is of the cascades in Deferred::Sun. The faces' commit comes before this frame's, so they read the last frame's shadows.
		std::string_view SharedShadowMapId()
		{
			return globals::features::volumetricShadows.loaded && Deferred::Sun().map ? VolumetricShadowsPasses::kShadowCopyId : std::string_view{};
		}

		void Install(Api::InstallContext& a_context)
		{
			a_context.RegisterFrameTexture({ .name = "volumetric shadows shadow map", .textureRegister = 18, .faces = true, .graphResources = { VolumetricShadowsPasses::kShadowCopyId }, .graphId = &SharedShadowMapId });
		}
	}

	Api::Feature Integration()
	{
		return { .name = "volumetric shadows", .install = &Install, .status = [] { return FeatureStatus(globals::features::volumetricShadows); } };
	}
}
