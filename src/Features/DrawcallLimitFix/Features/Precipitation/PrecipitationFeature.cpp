#include "Features/DrawcallLimitFix/Features/Precipitation/Precipitation.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <cstring>

namespace DCLF::Features::Precipitation
{
	namespace
	{
		/** @brief The particle shader's geometry under the scene's "Weather" node. */
		bool ClaimsGeometry(const Api::GeometryClaimFacts& a_facts)
		{
			static const REL::Relocation<const RE::NiRTTI*> particleRtti{ RE::BSParticleShaderProperty::Ni_RTTI };
			return a_facts.propertyRtti == particleRtti.get() && std::strcmp(a_facts.rootName, "Weather") == 0;
		}

		void Install(Api::InstallContext& a_context)
		{
			a_context.RegisterGeometryClaim({ .family = "precipitation", .claims = &ClaimsGeometry });
			InstallSetup();
			RegisterNativeCapture();
			logger::info("[DCLF] precipitation: the rain and snow are drawn at the EngineDraws anchor after the forward epoch");
		}
	}

	Api::Feature Feature()
	{
		return { .name = "precipitation", .install = &Install };
	}
}
