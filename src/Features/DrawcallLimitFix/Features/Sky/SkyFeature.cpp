// Sky: the engine's BSSkyShader draws drawn by the render graph in graph mode.
// The draws are computed in SkyBatches.cpp and SkyNative.cpp, the graph side is SkyDraws.cpp.

#include "Features/DrawcallLimitFix/Features/Sky/Sky.h"
#include "Features/DrawcallLimitFix/Features/Sky/SkyNative.h"
#include "RenderGraph/Engine/Engine.h"

#include <string>

namespace DCLF::Features::Sky
{
	namespace
	{
		void Install(Api::InstallContext&)
		{
			if (!Enabled())
				return;
			InstallSunQuery();
			Native::RegisterRootCapture();
			Family::AddSetup("sky", [] { return SkyDraws::Setup(); });
			logger::info("[DCLF] sky: on (graph mode): the sky and its cloud layers are drawn at the Sky and SkyReflections anchors");
		}

		std::string Status() { return SkyDraws::Status(); }
	}

	bool Enabled()
	{
		static const bool enabled = ::RenderGraph::Engine::GraphMode();
		return enabled;
	}

	Api::Feature Feature()
	{
		return { .name = "sky", .install = &Install, .status = &Status };
	}
}
