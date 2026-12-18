// Precipitation: the rain and snow drawn by the render graph. The capture and each pass's constants are
// PrecipitationNative.cpp, the graph side PrecipitationDraws.cpp.

#include "Features/DrawcallLimitFix/Features/Precipitation/Precipitation.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <cstring>
#include <string>

namespace DCLF::Features::Precipitation
{
	namespace
	{
		/** @brief The rain and snow: the particle shader's geometry under the scene's "Weather" node. */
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

		std::string Status()
		{
			return PrecipitationDraws::Status();
		}
	}

	Api::Feature Feature()
	{
		return { .name = "precipitation", .install = &Install, .status = &Status };
	}
}
