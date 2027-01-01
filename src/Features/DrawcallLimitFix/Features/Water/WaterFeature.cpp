#include "Features/DrawcallLimitFix/Features/Water/Draw/WaterDraw.h"
#include "Features/DrawcallLimitFix/Features/Water/Scene/WaterScene.h"
#include "Features/DrawcallLimitFix/Features/Water/Water.h"
#include "Features/DrawcallLimitFix/Features/Water/WaterNative.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <algorithm>
#include <array>

namespace DCLF::Features::Water
{
	namespace
	{
		/** @brief What the scene side does not draw, the family's batches do. */
		bool ClaimsGeometry(const Api::GeometryClaimFacts& a_facts)
		{
			static const REL::Relocation<const RE::NiRTTI*> waterRtti{ RE::BSWaterShaderProperty::Ni_RTTI };
			return a_facts.propertyRtti == waterRtti.get();
		}

		void Install(Api::InstallContext& a_context)
		{
			a_context.RegisterGeometryClaim({ .family = "water", .claims = &ClaimsGeometry });
			WaterScene::Install(a_context);
			Indirect::Register(a_context);
			Indirect::RegisterReport(a_context);
			Native::RegisterSceneCapture();
			Family::AddSetup("water", &WaterDraws::Setup);
			logger::info("[DCLF] water: plain water and the rest are drawn at the EngineDraws anchor, in the deferred+water stage (under water the surface in the sun stage)");
		}
	}

	Api::Feature Feature()
	{
		return { .name = "water", .install = &Install };
	}
}
