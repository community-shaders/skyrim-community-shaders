#pragma once

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/Api/Feature.h"

#include <span>
#include <string>
#include <vector>

namespace DCLF::Integrations
{
	// Each is in the folder of its name.
	// clang-format off
	namespace AdvancedSkin { Api::Feature Integration(); }
	namespace TerrainBlending { Api::Feature Integration(); }
	namespace LightLimitFix { Api::Feature Integration(); }
	namespace TruePBR { Api::Feature Integration(); }
	namespace LinearLighting { Api::Feature Integration(); }
	namespace SubsurfaceScattering { Api::Feature Integration(); }
	namespace ExtendedTranslucency { Api::Feature Integration(); }
	namespace ExtendedMaterials { Api::Feature Integration(); }
	namespace VolumetricShadows { Api::Feature Integration(); }
	namespace ExponentialHeightFog { Api::Feature Integration(); }
	namespace ViewAtmosphere { Api::Feature Integration(); }
	namespace CloudShadows { Api::Feature Integration(); }
	namespace DynamicCubemaps { Api::Feature Integration(); }
	namespace Skylighting { Api::Feature Integration(); }
	namespace TerrainShadows { Api::Feature Integration(); }
	namespace WaterEffects { Api::Feature Integration(); }
	namespace IBL { Api::Feature Integration(); }
	namespace PhysicalSky { Api::Feature Integration(); }
	namespace ScreenSpaceShadows { Api::Feature Integration(); }
	namespace ImprovedCamera { Api::Feature Integration(); }
	namespace InteriorSun { Api::Feature Integration(); }
	namespace TerrainVariation { Api::Feature Integration(); }
	namespace TerrainHelper { Api::Feature Integration(); }
	namespace HairSpecular { Api::Feature Integration(); }
	namespace WetnessEffects { Api::Feature Integration(); }
	// clang-format on

	/** @brief Any thread. In install order. */
	std::span<const Api::Feature> List();

	/** @brief Render thread. One "name: status" line per integration. */
	std::vector<std::string> StatusLines();
}
