#include "Features/DrawcallLimitFix/Integrations/IntegrationList.h"
#include "SceneRenderer/Extensions/IntegrationStatus.h"

#include "Features/ExponentialHeightFog.h"
#include "Features/ExponentialHeightFog/ExponentialHeightFogPasses.h"

#include <Render/Runtime/NullViews.h>

namespace DCLF::Integrations::ExponentialHeightFog
{
	namespace
	{
		// Prepass writes the volumes after the faces' commit, so the faces read last frame's. Before the first run they hold no fog.
		void Install(Api::InstallContext& a_context)
		{
			const bool loaded = globals::features::exponentialHeightFog.loaded;
			a_context.RegisterFrameTexture({ .name = "exponential height fog light scattering", .textureRegister = 19, .faces = true, .graphResources = { loaded ? ExponentialHeightFogPasses::kNearIntegratedId : std::string_view{} }, .declared = org::runtime::NullViewKind::Texture3D });
			a_context.RegisterFrameTexture({ .name = "exponential height fog far light scattering", .textureRegister = 22, .faces = true, .graphResources = { loaded ? ExponentialHeightFogPasses::kFarIntegratedId : std::string_view{} }, .declared = org::runtime::NullViewKind::Texture3D });
		}
	}

	Api::Feature Integration()
	{
		return { .name = "exponential height fog", .install = &Install, .status = [] { return FeatureStatus(globals::features::exponentialHeightFog); } };
	}
}
