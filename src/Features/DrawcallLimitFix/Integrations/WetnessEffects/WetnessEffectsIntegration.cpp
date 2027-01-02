#include "Features/DrawcallLimitFix/Integrations/IntegrationList.h"
#include "SceneRenderer/Extensions/IntegrationStatus.h"

#include "Features/WetnessEffects.h"

namespace DCLF::Integrations::WetnessEffects
{
	namespace
	{
		constexpr std::string_view kOcclusionId = "Engine::Depth::kPRECIPITATION_OCCLUSION_MAP";

		void Install(Api::InstallContext& a_context)
		{
			// The game's map. The reflection's faces read null.
			a_context.RegisterFrameTexture({ .name = "precipitation occlusion", .textureRegister = 70, .graphResources = { globals::features::wetnessEffects.loaded ? kOcclusionId : std::string_view{} } });
		}
	}

	Api::Feature Integration()
	{
		return { .name = "wetness effects", .install = &Install, .status = [] { return FeatureStatus(globals::features::wetnessEffects); } };
	}
}
