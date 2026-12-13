// Water: the engine's BSWaterShader draws drawn by the render graph in graph mode.
// The batches are in WaterBatches.cpp and WaterNative.cpp, the graph side is WaterDraws.cpp.

#include "Features/DrawcallLimitFix/Features/Water/Draw/WaterDraw.h"
#include "Features/DrawcallLimitFix/Features/Water/Scene/WaterScene.h"
#include "Features/DrawcallLimitFix/Features/Water/Water.h"
#include "Features/DrawcallLimitFix/Features/Water/WaterNative.h"
#include "RenderGraph/Engine/Native/Native.h"


#include <algorithm>
#include <array>
#include <string>

namespace DCLF::Features::Water
{
	namespace
	{
		void Install(Api::InstallContext& a_context)
		{
			// The scene side does not need graph mode. What it does not claim, the family's batches compute and draw.
			WaterScene::Install(a_context);
			// The water program family, its deferred ranges and their epochs.
			Indirect::Register(a_context);
			Indirect::RegisterEpochs(a_context);
			if (!Enabled())
				return;
			// The batches read the tracked shapes from the frame ticket.
			Native::RegisterSceneCapture();
			Family::AddSetup("water", [] { return WaterDraws::Setup(); });
			logger::info("[DCLF] water: on (graph mode): plain water is drawn by the water.mask and water.surface epochs, the rest at the EngineDraws anchor");
		}

		std::string Status()
		{
			return WaterDraws::Status();
		}
	}

	bool Enabled()
	{
		static const bool enabled = ::RenderGraph::Engine::GraphMode();
		return enabled;
	}

	Api::Feature Feature()
	{
		return { .name = "water", .install = &Install, .status = &Status };
	}
}
