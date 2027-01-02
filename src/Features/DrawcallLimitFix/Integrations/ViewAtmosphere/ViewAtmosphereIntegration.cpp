// Atmosphere and Fog's medium (Common/ViewAtmosphere.hlsli) as frame textures. DCLF's own buffers have the registers that the header
// gives the medium by default, t125-t127, so its draws read it elsewhere.

#include "Features/DrawcallLimitFix/Integrations/IntegrationList.h"
#include "SceneRenderer/Extensions/IntegrationStatus.h"

#include "Features/ViewAtmosphere.h"
#include "Features/ViewAtmosphere/ViewAtmospherePasses.h"
#include "Features/ViewAtmosphere/ViewAtmosphereReflection.h"

#include <Render/Runtime/NullViews.h>

namespace DCLF::Integrations::ViewAtmosphere
{
	namespace
	{
		// The reflection medium is published at setup, and its parameters say no medium in the runs it is not made in.
		void Install(Api::InstallContext& a_context)
		{
			const auto medium = [](std::string_view a_id) { return globals::features::viewAtmosphere.loaded ? a_id : std::string_view{}; };
			a_context.RegisterFrameTexture({ .name = "atmosphere and fog luminance", .textureRegister = 104, .faces = true, .graphResources = { medium(ViewAtmospherePasses::kLuminanceId) }, .facesGraphResources = { ViewAtmosphereReflection::kLuminanceId }, .declared = org::runtime::NullViewKind::Texture3D });
			a_context.RegisterFrameTexture({ .name = "atmosphere and fog transmittance", .textureRegister = 107, .faces = true, .graphResources = { medium(ViewAtmospherePasses::kTransmittanceId) }, .facesGraphResources = { ViewAtmosphereReflection::kTransmittanceId }, .declared = org::runtime::NullViewKind::Texture3D });
			a_context.RegisterFrameTexture({ .name = "atmosphere and fog parameters", .textureRegister = 108, .faces = true, .graphResources = { medium(ViewAtmospherePasses::kParametersId) }, .facesGraphResources = { ViewAtmosphereReflection::kParametersId }, .declared = org::runtime::NullViewKind::StructuredBuffer });
		}
	}

	Api::Feature Integration()
	{
		return { .name = "atmosphere and fog", .install = &Install, .status = [] { return FeatureStatus(globals::features::viewAtmosphere); } };
	}
}
