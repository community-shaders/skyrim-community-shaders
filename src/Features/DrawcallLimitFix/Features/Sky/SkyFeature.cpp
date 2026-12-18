// Sky: the engine's BSSkyShader draws drawn by the render graph.
// The draws are computed in SkyBatches.cpp and SkyNative.cpp, the graph side is SkyDraws.cpp.

#include "Features/DrawcallLimitFix/Features/Sky/Sky.h"
#include "Features/DrawcallLimitFix/Features/Sky/SkyNative.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <cstring>
#include <string>

namespace DCLF::Features::Sky
{
	namespace
	{
		/** @brief The sky's geometry: anything under the sky root ("Sky"), and the sky shader's objects elsewhere, such as the sun glare. */
		bool ClaimsGeometry(const Api::GeometryClaimFacts& a_facts)
		{
			static const REL::Relocation<const RE::NiRTTI*> skyRtti{ RE::BSSkyShaderProperty::Ni_RTTI };
			return a_facts.propertyRtti == skyRtti.get() || std::strcmp(a_facts.rootName, "Sky") == 0;
		}

		void Install(Api::InstallContext& a_context)
		{
			a_context.RegisterGeometryClaim({ .family = "sky", .claims = &ClaimsGeometry });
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
