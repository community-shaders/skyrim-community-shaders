#include "Features/DrawcallLimitFix/Features/MainView/MainView.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneDepth.h"
#include "SceneRenderer/Extensions/FrameBindings.h"

namespace DCLF::Features::MainView
{
	namespace
	{
		void Install(Api::InstallContext& a_context)
		{
			RegisterPasses(a_context);
			// No view: it is the main view's depth, so the reflection's faces read null.
			a_context.RegisterFrameTexture({ .name = "scene depth",
				.textureRegister = kSceneDepthRegister,
				.graphResources = { SceneDepth::kIds[0], SceneDepth::kIds[1] },
				.graphId = &SceneDepth::NotedId });
		}
	}

	Api::Feature Feature()
	{
		return { "main-view", &Install };
	}
}
