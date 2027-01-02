// DCLF's integrations in registration order. They install after every feature, so they may name what a feature registered.

#include "Features/DrawcallLimitFix/Integrations/IntegrationList.h"

#include <array>

namespace DCLF::Integrations
{
	std::span<const Api::Feature> List()
	{
		static const std::array kIntegrations{
			AdvancedSkin::Integration(),
			TerrainBlending::Integration(),
			LightLimitFix::Integration(),
			TruePBR::Integration(),
			LinearLighting::Integration(),
			SubsurfaceScattering::Integration(),
			ExtendedTranslucency::Integration(),
			ExtendedMaterials::Integration(),
			VolumetricShadows::Integration(),
			ExponentialHeightFog::Integration(),
			ViewAtmosphere::Integration(),
			CloudShadows::Integration(),
			DynamicCubemaps::Integration(),
			Skylighting::Integration(),
			TerrainShadows::Integration(),
			WaterEffects::Integration(),
			IBL::Integration(),
			PhysicalSky::Integration(),
			ScreenSpaceShadows::Integration(),
			ImprovedCamera::Integration(),
			InteriorSun::Integration(),
			TerrainVariation::Integration(),
			TerrainHelper::Integration(),
			HairSpecular::Integration(),
			WetnessEffects::Integration(),
		};
		return kIntegrations;
	}

	std::vector<std::string> StatusLines()
	{
		std::vector<std::string> lines;
		for (const auto& integration : List())
			lines.push_back(fmt::format("{}: {}", integration.name, integration.status()));
		return lines;
	}
}
