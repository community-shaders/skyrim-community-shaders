#include "ExtendedMaterials.h"
#include "../I18n/I18n.h"
#include "EnginePorts/Engine.h"
#include "Features/DrawcallLimitFix.h"
#include "Features/ExtendedMaterials/ORGTerrainVT.h"
#include "Features/ExtendedMaterials/TerrainPages.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/Publication.h"

#include "Features/LODBlending.h"
#include "Features/LinearLighting.h"
#include "Features/TerrainBlending.h"
#include "Features/TerrainHelper.h"
#include "Menu.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "ShaderCache.h"
#include "State.h"
#include "Testing/Testing.h"
#include "TruePBR.h"
#include "Utils/DebugSection.h"
#include "Utils/Hash.h"
#include "Utils/Zones.h"

#define I18N_KEY_PREFIX "feature.extended_materials."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	ExtendedMaterials::Settings,
	EnableComplexMaterial,
	EnableParallax,
	EnableTerrain,
	EnableHeightBlending,
	EnableShadows,
	EnableParallaxWarpingFix,
	EnableTerrainVT)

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
		if (auto bLandSpecular = CS_ENGINE_READ(Ini, Other, globals::game::iniSettingCollection)->GetSetting("bLandSpecular:Landscape"); bLandSpecular) {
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

	ImGui::SeparatorText(T(TKEY("terrain_vt"), "Terrain Virtual Texture"));
	ImGui::Checkbox(T(TKEY("enable_terrain_vt"), "Enable Terrain Virtual Texture"), (bool*)&settings.EnableTerrainVT);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("enable_terrain_vt_tooltip"),
							  "Blends the ground's texture layers once and keeps the result, instead of blending them again for every pixel of every frame. "
							  "Distant land then shows the same ground as nearby land, and with Terrain Blending objects blend into the ground they stand on. "
							  "Uses extra video memory. Takes effect after a restart."));
	}
	if ((settings.EnableTerrainVT != 0) != terrainVTAtBoot)
		ImGui::TextColored(globals::menu->GetTheme().StatusPalette.RestartNeeded, "%s", T(TKEY("terrain_vt_restart"), "Restart the game to apply this change."));
}

void ExtendedMaterials::DrawDebugSection()
{
	Util::DebugSection section;
	if (!section)
		return;

	const auto& k = terrainVT.OnGraph() ? terrainPages->Shown() : terrainVT.shown;
	ImGui::SeparatorText(T(TKEY("terrain_vt"), "Terrain Virtual Texture"));
	ImGui::Text(T(TKEY("vt_tiles"), "Tiles: %u used, %u ready of %u"), k.tilesUsed, k.tilesReady, k.tileCount);
	ImGui::Text(T(TKEY("vt_window"), "Last window: %u frames, %u readbacks, %u pages requested, %u pending"), k.frames, k.readbacks, k.requested, k.pending);
	ImGui::Text(T(TKEY("vt_bakes"), "Bakes: %u taken, %u finished, %u incomplete, %u skipped, %u allocation failures"), k.taken, k.finished, k.incomplete, k.skipped, k.allocFailed);
	ImGui::Text(T(TKEY("vt_evictions"), "Evictions: %u LRU, %u stale by rectangle, %u by reset, %u live entries cleared"), k.lruEvicted, k.rectEvicted, k.allEvicted, k.entriesCleared);
	ImGui::Text(T(TKEY("vt_cells"), "Loaded-cell changes: %u, LOD cell uploads: %u"), k.cellChanges, k.lodUploads);
	std::string perMip;
	for (const uint32_t n : k.requestedPerMip)
		perMip += std::to_string(n) + " ";
	ImGui::Text(T(TKEY("vt_per_mip"), "Requests per mip: %s"), perMip.c_str());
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

void ExtendedMaterials::PostPostLoad()
{
	// The graph renderer binds the layer from its own material records.
	if (!RenderGraph::Engine::GraphMode()) {
		stl::write_vfunc<0x2, SetupTechnique>(RE::VTABLE_BSLightingShader[0]);
		stl::write_vfunc<0x4, SetupMaterial>(RE::VTABLE_BSLightingShader[0]);
	}

	// The terrain virtual texture bakes from the terrain passes Terrain Blending's hooks collect.
	TerrainBlending::Hooks::Install();
	Snapshot::RegisterCapture(&ExtendedMaterials::Capture);
	// A test compares land drawn through the pages with land that blends its layers itself, at one view.
	::Testing::RegisterFeatureCommand("emat", "terrain-pages", [](const std::string& a_arg, std::string& a_error) {
		using Mode = TerrainPages::TestMode;
		const auto mode = a_arg == "on" ? std::optional(Mode::Pages) : a_arg == "direct" ? std::optional(Mode::Direct) :
		                                                           a_arg == "broken"     ? std::optional(Mode::Broken) :
		                                                                                   std::nullopt;
		if (!mode) {
			a_error = "on, direct or broken";
			return false;
		}
		const auto& pages = globals::features::extendedMaterials.terrainPages;
		if (!pages) {
			a_error = "the terrain virtual texture is off";
			return false;
		}
		pages->SetTestMode(*mode);
		return true;
	});
}

RE::TESWorldSpace* ExtendedMaterials::LandWorldSpace()
{
	auto* player = RE::PlayerCharacter::GetSingleton();
	auto* parentCell = player ? player->GetParentCell() : nullptr;
	if (!parentCell || parentCell->IsInteriorCell())
		return nullptr;
	auto* tes = RE::TES::GetSingleton();
	return tes ? Util::GetLandDataWorldspace(tes->GetRuntimeData2().worldSpace) : nullptr;
}

void ExtendedMaterials::Capture(Snapshot::Builder& a_builder)
{
	const auto& feature = globals::features::extendedMaterials;
	if (!feature.loaded || !feature.terrainVT.OnGraph())
		return;
	Block block{};
	block.landWorldSpace = LandWorldSpace();
	if (block.landWorldSpace)
		block.landCells = TerrainVTBake::LoadedLandCells();
	a_builder.Set(std::move(block));
}

void ExtendedMaterials::SetupResources()
{
	heightPyramids.SetupResources();
	terrainVTAtBoot = settings.EnableTerrainVT != 0;
	if (!terrainVTAtBoot)
		return;
	if (RenderGraph::Engine::GraphMode()) {
		ORGTerrainVT::Get().Setup();
		terrainPages = std::make_shared<TerrainPages>(terrainVT, terrainVTBake, lodTerrain);
		terrainPages->Setup();
		return;
	}
	lodTerrain.SetupResources();
	terrainVT.SetupResources();
	terrainVTBake.SetupResources();
}

uint64_t ExtendedMaterials::TerrainVTContentKey() const
{
	// What a page holds depends on these: the blend, the parallax gate of the height blend, the TruePBR encoding,
	// whether the land's vertex colours tint it (LOD Blending), and the curve decoding its diffuse (Linear Lighting).
	size_t contentKey = (settings.EnableHeightBlending ? 1ull : 0ull) | (settings.EnableParallax ? 2ull : 0ull) | (settings.EnableTerrain ? 4ull : 0ull) |
	                    (globals::features::lodBlending.settings.DisableTerrainVertexColors ? 8ull : 0ull);
	const auto& linearLighting = globals::features::linearLighting.settings;
	for (const float value : { linearLighting.diffuseGamma, linearLighting.diffuseMidReflectance, linearLighting.diffuseWhiteReflectance })
		Util::CombineHash(contentKey, std::hash<float>{}(value));
	return contentKey;
}

void ExtendedMaterials::EarlyPrepass()
{
	if (terrainVT.OnGraph()) {
		DCLF_ZONE("CS.TerrainVT.EarlyPrepass");
		static const std::vector<std::pair<int32_t, int32_t>> kNoCells;
		const auto* block = Snapshot::CurrentBlock<Block>();
		// No land to page in an interior or outside the world, nor behind a loading screen, where no land is drawn.
		terrainPages->BeginFrame(block ? block->landCells : kNoCells, TerrainVTContentKey(), block && block->landWorldSpace && !globals::state->IsMainOrLoadingMenuOpen());
	} else {
		static uint64_t world = 0;
		static RE::TESWorldSpace* lastWorldSpace = nullptr;
		if (auto* current = LodTerrain::CurrentLandWorldSpace(); std::exchange(lastWorldSpace, current) != current)
			++world;
		lodTerrain.Update(LodTerrain::CurrentView(world));
		terrainVT.Update();
		// A LOD cell that finished loading changes the LOD background of the pages over it.
		for (const auto& [x, y] : lodTerrain.TakeUploadedCells()) {
			constexpr float kCell = 4096.0f;
			++terrainVT.counters.lodUploads;
			terrainVT.InvalidateWorldRect(x * kCell, y * kCell, (x + 1) * kCell, (y + 1) * kCell);
		}
	}
	// The draw-time shader caches key on the descriptor alone, so a gate change must drop the variants compiled
	// with the other EM_TERRAIN_VT state.
	const bool vtActive = TerrainVTActive();
	if (terrainVTWasActive && *terrainVTWasActive != vtActive) {
		globals::shaderCache->Clear(RE::BSShader::Type::Lighting);
		globals::shaderCache->Clear(RE::BSShader::Type::Utility);
		// Drawcall Limit Fix's programs are kept until their shader files are reloaded.
		if (RenderGraph::Engine::GraphMode())
			RenderGraphRuntime::RequestShaderReload("Data/Shaders/Lighting.hlsl");
	}
	terrainVTWasActive = vtActive;
}

void ExtendedMaterials::ClearShaderCache()
{
	heightPyramids.ClearShaderCache();
	if (terrainPages) {
		terrainPages->Reset();
		return;
	}
	terrainVT.ClearShaderCache();
	terrainVTBake.ClearShaderCache();
}

std::vector<std::pair<std::string_view, std::string_view>> ExtendedMaterials::GetShaderDefineOptions()
{
	std::vector<std::pair<std::string_view, std::string_view>> options;
	if (TerrainVTActive())
		options.emplace_back("EM_TERRAIN_VT", "");
	return options;
}

bool ExtendedMaterials::TerrainVTActive() const
{
	if (RenderGraph::Engine::GraphMode())
		return terrainVT.OnGraph() && terrainVT.Enabled() && !lodTerrain.Failed() && globals::features::drawcallLimitFix.DrawsExteriorsOnGpu();
	return terrainVT.Enabled() && !lodTerrain.Failed() && !terrainVTBake.Failed() && TerrainBlending::Hooks::installed;
}

void ExtendedMaterials::BakeTerrainVT(const std::vector<TerrainVTBake::TerrainPass>& passes, const std::function<void(size_t index)>& draw)
{
	// Graph mode bakes at Prepass (TerrainPages).
	if (terrainVT.OnGraph())
		return;
	terrainVTBake.Bake(terrainVT, lodTerrain, passes, TerrainVTContentKey(), draw);
}

void ExtendedMaterials::PrepareHeightPyramids(ID3D11DeviceContext* context)
{
	auto* state = globals::state;
	auto* shader = state->currentShader;
	if (shader && shader->shaderType.get() == RE::BSShader::Type::Utility) {
		// LOD land's depth pass snaps its vertices as the Lighting pass does (Utility.hlsl). Bound whenever the
		// Lighting pass binds it, so a snapping variant compiled while the RVT was active reads the same heights.
		if (state->currentVertexDescriptor & static_cast<uint32_t>(SIE::ShaderCache::UtilityShaderFlags::LodLandscape))
			lodTerrain.BindForLodLand(context);
		return;
	}
	if (!shader || shader->shaderType.get() != RE::BSShader::Type::Lighting)
		return;

	using Technique = SIE::ShaderCache::LightingShaderTechniques;
	using Flag = SIE::ShaderCache::LightingShaderFlags;

	const uint32_t descriptor = state->currentPixelDescriptor;
	const Technique technique = SIE::ShaderCache::GetLightingTechnique(descriptor);
	const bool truePbr = (descriptor & static_cast<uint32_t>(Flag::TruePbr)) != 0;
	auto& permutation = state->permutationData;
	auto& stateData = globals::game::shadowState->GetRuntimeData();
	auto boundSRV = [&](uint32_t slot) { return REX::W32::AsReal(stateData.PSTexture[slot]); };

	// Sources this draw does not resolve stay on slice 0 (full range).
	uint16_t slices[8]{};
	// Landscape parallax traces the terrain virtual texture's height layer, so landscape draws resolve no pyramids.
	if (technique != Technique::MTLand && technique != Technique::MTLandLODBlend) {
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

	// Bound for every Lighting draw so no permutation can read an unbound t24.
	heightPyramids.Bind(context);
	if (technique == Technique::MTLand || technique == Technique::MTLandLODBlend) {
		terrainVT.Bind(context);
	} else if (technique == Technique::LODLand || technique == Technique::LODLandNoise) {
		terrainVT.Bind(context);
		// LOD land's vertex shader snaps its vertices to the LAND heights, so its edge meets the loaded land.
		lodTerrain.BindForLodLand(context);
	} else if (globals::features::terrainBlending.useTerrainVT) {
		// Objects fade into the ground through the virtual texture, at the height LodTerrain's LAND data gives.
		terrainVT.Bind(context);
		lodTerrain.Bind(context, false);
	}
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
