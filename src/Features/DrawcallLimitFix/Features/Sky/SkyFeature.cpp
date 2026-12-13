// Sky: the engine's BSSkyShader draws drawn by the render graph.
// The draws are computed in SkyBatches.cpp and SkyNative.cpp, the graph side is SkyDraws.cpp.

#include "Features/DrawcallLimitFix/Features/Sky/Sky.h"
#include "Features/DrawcallLimitFix/Features/Sky/SkyNative.h"

#include <string>

namespace DCLF::Features::Sky
{
	namespace
	{
		void Install(Api::InstallContext&)
		{
			InstallSunQuery();
			Native::RegisterRootCapture();
			Family::AddSetup("sky", &SkyDraws::Setup);
			logger::info("[DCLF] sky: the sky and its cloud layers are drawn at the Sky and SkyReflections anchors");
		}

		std::string Status() { return SkyDraws::Status(); }
	}

	Api::Feature Feature()
	{
		return { .name = "sky", .install = &Install, .status = &Status };
	}
}
