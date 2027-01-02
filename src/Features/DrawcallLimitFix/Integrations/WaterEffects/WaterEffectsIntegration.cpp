#include "Features/DrawcallLimitFix/Integrations/IntegrationList.h"
#include "SceneRenderer/Extensions/IntegrationStatus.h"

#include "Features/WaterEffects.h"

namespace DCLF::Integrations::WaterEffects
{
	namespace
	{
		void Install(Api::InstallContext& a_context)
		{
			a_context.RegisterFrameTexture({ .name = "water effects caustics", .textureRegister = 65, .faces = true, .graphResources = { ::WaterEffects::kCausticsId } });
		}
	}

	Api::Feature Integration()
	{
		return { .name = "water effects", .install = &Install, .status = [] { return FeatureStatus(globals::features::waterEffects); } };
	}
}
