#include "Features/DrawcallLimitFix/Integrations/IntegrationList.h"
#include "SceneRenderer/Extensions/IntegrationStatus.h"

#include "Features/TerrainShadows.h"
#include "Features/TerrainShadows/TerrainShadowsPasses.h"

namespace DCLF::Integrations::TerrainShadows
{
	namespace
	{
		void Install(Api::InstallContext& a_context)
		{
			// The faces' commit follows the shadow maps, so the map is this frame's there too.
			a_context.RegisterFrameTexture({ .name = "terrain shadows height", .textureRegister = 60, .faces = true, .graphResources = { TerrainShadowsPasses::kShadowHeightId } });
		}
	}

	Api::Feature Integration()
	{
		return { .name = "terrain shadows", .install = &Install, .status = [] { return FeatureStatus(globals::features::terrainShadows); } };
	}
}
