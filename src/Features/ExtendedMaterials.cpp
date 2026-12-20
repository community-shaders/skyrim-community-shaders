#include "ExtendedMaterials.h"
#include "../I18n/I18n.h"
#include "ShaderCache.h"
#include "State.h"

#define I18N_KEY_PREFIX "feature.extended_materials."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	ExtendedMaterials::Settings,
	EnableComplexMaterial,
	EnableParallax,
	EnableTerrain,
	EnableHeightBlending,
	EnableShadows,
	EnableParallaxWarpingFix)

namespace
{
	using LightingFlags = SIE::ShaderCache::LightingShaderFlags;
	constexpr auto projectedUV = static_cast<uint32_t>(LightingFlags::ProjectedUV);
	constexpr auto multilayer = SIE::ShaderCache::LightingShaderTechniques::MultilayerParallax;

	bool IsProjectedMultilayer(uint32_t descriptor)
	{
		return (descriptor & projectedUV) && SIE::ShaderCache::GetLightingTechnique(descriptor) == multilayer;
	}

	struct SetupTechnique
	{
		static bool thunk(RE::BSLightingShader* shader, uint32_t technique)
		{
			if (func(shader, technique))
				return true;

			// While the combined shaders are unavailable, retry the whole technique so
			// SetupGeometry also skips the projection and leaves the layer in t8.
			const auto raw = technique - SIE::ShaderCache::LightingTechniqueStart;
			return IsProjectedMultilayer(raw) && func(shader, (raw & ~projectedUV) + SIE::ShaderCache::LightingTechniqueStart);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct SetupMaterial
	{
		static void thunk(RE::BSLightingShader* shader, const RE::BSLightingShaderMaterialBase* material)
		{
			if (!material)
				return;

			func(shader, material);
			if (!IsProjectedMultilayer(shader->currentRawTechnique) || !globals::state->customPixelShader ||
				material->GetFeature() != RE::BSShaderMaterial::Feature::kMultilayerParallax)
				return;

			// SetupGeometry binds the projected normal over the inner layer at t8.
			// Keep the layer in the free non-landscape slot for the entire material batch.
			constexpr uint32_t layerSlot = 7;
			const auto& layer = static_cast<const RE::BSLightingShaderMaterialMultiLayerParallax*>(material)->layerTexture;
			globals::game::shadowState->SetPSTexture(layerSlot, layer ? layer->rendererTexture : nullptr);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};
}

void ExtendedMaterials::PostPostLoad()
{
	stl::write_vfunc<0x2, SetupTechnique>(RE::VTABLE_BSLightingShader[0]);
	stl::write_vfunc<0x4, SetupMaterial>(RE::VTABLE_BSLightingShader[0]);
}

void ExtendedMaterials::GenerateShaderPermutations(RE::BSShader* shader)
{
	if (shader->shaderType != RE::BSShader::Type::Lighting)
		return;

	// Single-pass MATO uses the projected-UV vertex layout, with or without vertex colors.
	constexpr auto projectedMLP = (static_cast<uint32_t>(multilayer) << 24) | projectedUV;
	constexpr auto vc = static_cast<uint32_t>(LightingFlags::VC);
	for (auto vertex : { projectedMLP, projectedMLP | vc })
		globals::shaderCache->GetVertexShader(*shader, vertex, true);

	// Lighting pixel descriptors always carry VC, even when the vertex shader supplies white.
	for (auto pixel : { projectedMLP | vc, projectedMLP | vc | static_cast<uint32_t>(LightingFlags::DoAlphaTest) }) {
		auto vertex = projectedMLP;
		globals::state->ModifyShaderLookup(*shader, vertex, pixel);
		globals::shaderCache->GetPixelShader(*shader, pixel, true);
		globals::state->ModifyShaderLookup(*shader, vertex, pixel, true);
		globals::shaderCache->GetPixelShader(*shader, pixel, true);
	}
}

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
