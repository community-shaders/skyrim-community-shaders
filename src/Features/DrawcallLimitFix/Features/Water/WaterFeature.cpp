// Water: the engine's BSWaterShader draws drawn by the render graph.
// The batches are in WaterBatches.cpp and WaterNative.cpp, the graph side is WaterDraws.cpp.

#include "Features/DrawcallLimitFix/Features/Water/Draw/WaterDraw.h"
#include "Features/DrawcallLimitFix/Features/Water/Scene/WaterScene.h"
#include "Features/DrawcallLimitFix/Features/Water/Water.h"
#include "Features/DrawcallLimitFix/Features/Water/WaterNative.h"
#include "RenderGraph/Frame/Recipe.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <algorithm>
#include <array>
#include <string>

namespace DCLF::Features::Water
{
	namespace
	{
		/** @brief The water shader's objects. What the scene side does not draw, the family's batches do. */
		bool ClaimsGeometry(const Api::GeometryClaimFacts& a_facts)
		{
			static const REL::Relocation<const RE::NiRTTI*> waterRtti{ RE::BSWaterShaderProperty::Ni_RTTI };
			return a_facts.propertyRtti == waterRtti.get();
		}

		void Install(Api::InstallContext& a_context)
		{
			a_context.RegisterGeometryClaim({ .family = "water", .claims = &ClaimsGeometry });
			// The scene side does not need graph mode. What it does not claim, the family's batches compute and draw.
			WaterScene::Install(a_context);
			// The water program family, its deferred ranges and their epochs, if the schedule has them.
			Indirect::Register(a_context);
			Indirect::RegisterEpochs(a_context);
			// The batches read the tracked shapes from the frame ticket.
			Native::RegisterSceneCapture();
			Family::AddSetup("water", &WaterDraws::Setup);
			if (::RenderGraph::Frame::Recipes::WaterInDeferredStage())
				logger::info("[DCLF] water: plain water and the rest are drawn at the EngineDraws anchor, in the deferred+water stage (under water the surface in the sun stage)");
			else
				logger::info("[DCLF] water: plain water is drawn by the water.mask and water.surface epochs, the rest at the EngineDraws anchor (CS_DCLF_WATER_STAGE=0)");
		}

		std::string Status()
		{
			return WaterDraws::Status();
		}
	}

	Api::Feature Feature()
	{
		return { .name = "water", .install = &Install, .status = &Status };
	}
}
