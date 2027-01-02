#include "Features/DrawcallLimitFix/Integrations/IntegrationList.h"
#include "SceneRenderer/Extensions/IntegrationStatus.h"

#include "Features/HairSpecular.h"

namespace DCLF::Integrations::HairSpecular
{
	namespace
	{
		void Install(Api::InstallContext& a_context)
		{
			a_context.RegisterFrameTexture({ .name = "hair specular tangent shift", .textureRegister = 73, .graphResources = { ::HairSpecular::kTangentShiftId } });
		}
	}

	Api::Feature Integration()
	{
		return { .name = "hair specular", .install = &Install, .status = [] { return FeatureStatus(globals::features::hairSpecular); } };
	}
}
