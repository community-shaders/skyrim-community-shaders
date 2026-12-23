// Terrain Variation on meshes: the conditions of TerrainVariation::BSLightingShader_SetupGeometry, split between the property's capture
// (the material's texture) and the join (the property's flags and the alpha property).

#include "Features/DrawcallLimitFix/Integrations/TerrainVariation/TerrainVariation.h"
#include "SceneRenderer/Extensions/IntegrationStatus.h"
#include "SceneRenderer/Extensions/ObjectContributors.h"

#include "Features/TerrainVariation.h"
#include "Globals.h"

#include <cstdint>

namespace DCLF::Integrations::TerrainVariation
{
	namespace
	{
		using Flag = RE::BSShaderProperty::EShaderPropertyFlag;

		constexpr std::uint64_t kExcludedFlags = static_cast<std::uint64_t>(Flag::kMultiTextureLandscape) | static_cast<std::uint64_t>(Flag::kLODLandscape) |
		                                         static_cast<std::uint64_t>(Flag::kDecal) | static_cast<std::uint64_t>(Flag::kDynamicDecal);

		std::uint16_t CaptureTexture(const RE::BSShaderProperty& a_property)
		{
			auto& variation = globals::features::terrainVariation;
			const auto* material = static_cast<const RE::BSLightingShaderMaterialBase*>(a_property.material);
			// Offsetting a UV only makes sense under wrap addressing.
			if (!variation.loaded || !material || !material->diffuseTexture ||
				material->textureClampMode != static_cast<std::int32_t>(RE::BSGraphics::TextureAddressMode::kWrapSWrapT))
				return 0;
			return variation.IsLandscapeDiffuseTexture(material->diffuseTexture->name) ? kLandscapeTexture : std::uint16_t(0);
		}

		// Alpha tested meshes are foliage cards and decals, where shifting UVs would be destructive.
		bool TakesVariation(const Api::LightingJoinView& a_view)
		{
			return (a_view.contributorBits & kLandscapeTexture) && !(a_view.PropertyFlags() & kExcludedFlags) && !a_view.leaf.AlphaTesting();
		}

		void Install(Api::InstallContext& a_context)
		{
			a_context.RegisterPropertyBits({ .name = "landscape texture", .bits = kLandscapeTexture, .capture = &CaptureTexture });
			a_context.RegisterFeatureObjectBit({ .bit = kFeatureMeshVariation, .applies = &TakesVariation, .recordFlag = kRecordMeshVariation });
		}
	}

	Api::Feature Integration()
	{
		return { .name = "terrain variation", .install = &Install, .status = [] { return FeatureStatus(globals::features::terrainVariation); } };
	}
}
