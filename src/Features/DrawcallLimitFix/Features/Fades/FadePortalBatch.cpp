#include "SceneRenderer/Extensions/CullInputs.h"
#include "SceneRenderer/Extensions/PassContext.h"
#include "SceneRenderer/Render/Main/Resources.h"
#include "Features/DrawcallLimitFix/Features/Fades/FadeScene.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

namespace DCLF::Features::Fades
{
	namespace
	{
		std::shared_ptr<const void> Setup(const Api::PassSetup& a_setup) { return SharedSceneOf(a_setup.scene); }
		std::shared_ptr<org::RenderPass> Make(const Api::PassContext& a_context)
		{
			const auto resources = a_context.Main();
			const auto scene = SharedSceneOf(*resources->scene);
			return Portals::MakeBatchPass(resources, scene ? scene->portalBatch : nullptr, a_context.segment);
		}
	}

	void RegisterPortalBatchPasses(Api::InstallContext& a_context)
	{
		a_context.RegisterPass({ .key = "fades.portal-evaluate", .passName = "cs.dclf.z.fade-portal-evaluate", .queue = Api::PassQueue::Compute, .make = &Make, .setup = &Setup });
	}
}
