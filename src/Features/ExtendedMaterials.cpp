#include "ExtendedMaterials.h"
#include "../I18n/I18n.h"

#include "Features/TerrainHelper.h"
#include "ShaderCache.h"
#include "State.h"
#include "TruePBR.h"

#define I18N_KEY_PREFIX "feature.extended_materials."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	ExtendedMaterials::Settings,
	EnableComplexMaterial,
	EnableParallax,
	EnableTerrain,
	EnableHeightBlending,
	EnableShadows,
	EnableParallaxWarpingFix)

void ExtendedMaterials::DataLoaded()
{
	if (settings.EnableTerrain) {
		if (auto bLandSpecular = globals::game::iniSettingCollection->GetSetting("bLandSpecular:Landscape"); bLandSpecular) {
			if (!bLandSpecular->data.b) {
				logger::info("[CPM] Changing bLandSpecular from {} to {} to support Terrain Parallax", bLandSpecular->data.b, true);
				bLandSpecular->data.b = true;
			}
		}
	}
}

void ExtendedMaterials::DrawSettings()
{
	ImGui::Checkbox(T(TKEY("enable_complex_material"), "Enable Complex Material"), (bool*)&settings.EnableComplexMaterial);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("enable_complex_material_tooltip"),
							  "Enables support for the Complex Material specification which makes use of the environment mask. "
							  "This includes parallax, as well as more realistic metals and specular reflections. "
							  "May lead to some warped textures on modded content which have an invalid alpha channel in their environment mask. "));
	}

	ImGui::SeparatorText(T(TKEY("parallax"), "Parallax"));
	ImGui::Checkbox(T(TKEY("enable_parallax"), "Enable Parallax"), (bool*)&settings.EnableParallax);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("enable_parallax_tooltip"), "Enables parallax on standard meshes made for parallax."));
	}

	if (ImGui::Checkbox(T(TKEY("enable_legacy_terrain"), "Enable Legacy Terrain"), (bool*)&settings.EnableTerrain)) {
		if (settings.EnableTerrain) {
			DataLoaded();
		}
	}
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("enable_legacy_terrain_tooltip"),
							  "Enables terrain parallax using the alpha channel of each landscape texture. "
							  "Therefore, all landscape textures must support parallax for this effect to work properly. "));
	}
	ImGui::Checkbox(T(TKEY("enable_height_blending"), "Enable Terrain Height Blending"), (bool*)&settings.EnableHeightBlending);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("enable_height_blending_tooltip"), "Enables landscape texture blending based on parallax. "));
	}
	ImGui::Checkbox(T(TKEY("enable_parallax_warping_fix"), "Enable Parallax Warping Fix"), (bool*)&settings.EnableParallaxWarpingFix);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("enable_parallax_warping_fix_tooltip"), "Enables a fix reducing parallax scale on curved and smooth normal triangles."));
	}

	ImGui::Checkbox(T(TKEY("enable_shadows"), "Enable Soft Shadows"), (bool*)&settings.EnableShadows);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("enable_shadows_tooltip"),
							  "Enables cheap soft shadows when using parallax. "
							  "This applies to all directional and point lights. "));
	}
}

#undef I18N_KEY_PREFIX

void ExtendedMaterials::LoadSettings(json& o_json)
{
	settings = o_json;
}

void ExtendedMaterials::SaveSettings(json& o_json)
{
	o_json = settings;
}

void ExtendedMaterials::RestoreDefaultSettings()
{
	settings = {};
}

void ExtendedMaterials::SetupResources()
{
	heightPyramids.SetupResources();
}

void ExtendedMaterials::ClearShaderCache()
{
	heightPyramids.ClearShaderCache();
}

void ExtendedMaterials::PrepareHeightPyramids(ID3D11DeviceContext* context)
{
	auto* state = globals::state;
	auto* shader = state->currentShader;
	if (!shader || shader->shaderType.get() != RE::BSShader::Type::Lighting)
		return;

	using Technique = SIE::ShaderCache::LightingShaderTechniques;
	using Flag = SIE::ShaderCache::LightingShaderFlags;
	using ExtraFeature = State::ExtraFeatureDescriptors;

	const uint32_t descriptor = state->currentPixelDescriptor;
	const Technique technique = SIE::ShaderCache::GetLightingTechnique(descriptor);
	const bool truePbr = (descriptor & static_cast<uint32_t>(Flag::TruePbr)) != 0;
	auto& permutation = state->permutationData;
	auto& stateData = globals::game::shadowState->GetRuntimeData();
	auto boundSRV = [&](uint32_t slot) { return REX::W32::AsReal(stateData.PSTexture[slot]); };

	// Sources this draw does not resolve stay on slice 0 (full range).
	uint16_t slices[8]{};
	if (technique == Technique::MTLand || technique == Technique::MTLandLODBlend) {
		// Mirrors LANDSCAPE_PARALLAX_ENABLED and the per-layer fetch selection in
		// ExtendedMaterialsTerrain.hlsli (EM_TERRAIN_LAYER_BOUNDS).
		const uint32_t extra = permutation.ExtraFeatureDescriptor;
		const bool thDisplacement = (extra & static_cast<uint32_t>(ExtraFeature::THLandHasDisplacement)) != 0;
		const bool enabled = truePbr ? settings.EnableParallax : (settings.EnableTerrain || (settings.EnableParallax && thDisplacement));
		if (enabled) {
			auto& terrainHelper = globals::features::terrainHelper;
			for (uint32_t layer = 0; layer < 6; ++layer) {
				if (truePbr) {
					slices[layer] = heightPyramids.Acquire(globals::features::truePBR.GetLandscapeDisplacementSRV(layer), 0);
				} else if (terrainHelper.loaded && (extra & (1u << layer)) != 0) {
					slices[layer] = heightPyramids.Acquire(terrainHelper.GetDisplacementSRV(layer), 0);
				} else {
					slices[layer] = heightPyramids.Acquire(boundSRV(layer), 3);
				}
			}
		}
	} else {
		if (settings.EnableParallax) {
			if (truePbr) {
				slices[0] = heightPyramids.Acquire(boundSRV(4), 0);
			} else if (technique == Technique::Parallax || technique == Technique::ParallaxOcc) {
				slices[0] = heightPyramids.Acquire(boundSRV(3), 0);
			}
		}
		if (settings.EnableComplexMaterial && !truePbr &&
			(technique == Technique::Envmap || technique == Technique::MultilayerParallax || technique == Technique::Eye)) {
			slices[1] = heightPyramids.Acquire(boundSRV(5), 3);
		}
	}

	for (uint32_t i = 0; i < 4; ++i)
		permutation.HeightPyramidSlices[i] = static_cast<uint32_t>(slices[i * 2]) | (static_cast<uint32_t>(slices[i * 2 + 1]) << 16);

	// Bound for every Lighting draw so no permutation can read an unbound t104.
	heightPyramids.Bind(context);
}

bool ExtendedMaterials::HasShaderDefine(RE::BSShader::Type shaderType)
{
	switch (shaderType) {
	case RE::BSShader::Type::Lighting:
	case RE::BSShader::Type::Grass:
		return true;
	default:
		return false;
	}
}
