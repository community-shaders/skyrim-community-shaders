#include "Features/DrawcallLimitFix/Features/LocalLights/LightContextResources.h"
#include "Features/DrawcallLimitFix/Features/LocalLights/LocalLights.h"
#include "Features/DrawcallLimitFix/Features/LocalLights/LocalShadowLights.h"

#include "SceneRenderer/Api/LightVolumes.h"
#include "SceneRenderer/Extensions/ClassifyInputs.h"

namespace DCLF::Features::LocalLights
{
	namespace
	{
		void Install(Api::InstallContext& a_context)
		{
			RegisterStrictGates(a_context);
		}
	}

	Api::Feature Feature()
	{
		return { .name = "local lights", .install = &Install };
	}
}

namespace SceneRenderer::Api
{
	std::uint64_t LandscapeLightFlags() { return DCLF::Features::LocalLights::kLandscapeFlags; }

	void SampleLightVolumes(std::vector<Draws::GpuShadowVolume>& a_out) { DCLF::LocalShadowLights::SampleVolumes(a_out); }

	// Without Light Limit Fix the Lighting draws use the frame's point light table.
	bool PointLightsActive() { return !Extensions::ClassifyInputOn(ClassifyInput::LightLimitFix); }

	std::uint32_t SamplePointLights(PointLight* a_out, std::uint32_t a_capacity) { return DCLF::LocalShadowLights::SamplePointLights(a_out, a_capacity); }
}
