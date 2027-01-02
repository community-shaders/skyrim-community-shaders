#include "Features/DrawcallLimitFix/Features/Decals/Decals.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

namespace DCLF::Features::Decals
{
	namespace
	{
		void Install(Api::InstallContext& a_context)
		{
			// Engine geometry groups 3, 2 and 4. A layer is the additional property's passes, hint 12, drawn as decal group 3. Blended decals come after Terrain Blending's groups, which use orders 2 and 3.
			a_context.RegisterMainRange({ .slot = kOpaqueRange, .name = "decals-opaque", .order = 0, .depthPrepass = true });
			a_context.RegisterMainRange({ .slot = kLayerRange, .name = "decals-layers", .order = 1 });
			a_context.RegisterMainRange({ .slot = kBlendedRange, .name = "decals-blended", .order = 4 });
			const auto order = RegisterOrder(a_context);
			a_context.RegisterReportLines({ .name = "decals", .point = Api::ReportPoint::Coordinator, .component = order, .componentText = &UnplacedLines });
		}
	}

	Api::Feature Feature()
	{
		return { "decals", &Install, &InstallDecalHooks };
	}
}
