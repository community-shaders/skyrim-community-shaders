#include "TerrainVariation.h"
#include "../Util.h"
#include "I18n/I18n.h"
#include "Menu.h"
#include "Menu/Fonts.h"
#include "Snapshot/EngineReads.h"

#include <cctype>

#define I18N_KEY_PREFIX "feature.terrain_variation."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	TerrainVariation::Settings,
	enableMeshSupport)

void TerrainVariation::DrawSettings()
{
	{
		MenuFonts::FontRoleGuard bodyGuard(Menu::FontRole::Body);
		ImGui::TextWrapped("%s", T(TKEY("always_enabled_note"),
									 "Terrain Variation is always enabled when installed. To turn it off, use Disable at Boot."));
	}

	ImGui::Spacing();

	bool meshSupport = settings.enableMeshSupport != 0;
	if (ImGui::Checkbox(T(TKEY("enable_mesh_support"), "Enable Mesh Support"), &meshSupport)) {
		settings.enableMeshSupport = meshSupport ? 1u : 0u;
		logger::info("TerrainVariation mesh support setting changed to: {}", settings.enableMeshSupport != 0);
	}
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("enable_mesh_support_tooltip"),
							  "Applies the tiling fix to meshes that share a texture with the landscape surface, such as dirt cliffs, rocks and mountain slabs.\nTree branches, roots, foliage and decals are never affected."));
	}
}

#undef I18N_KEY_PREFIX

namespace
{
	constexpr std::string_view LandscapeDirectory = "landscape/";

	std::string CanonicaliseTexturePath(std::string_view a_path)
	{
		std::string canonical(a_path);
		for (auto& character : canonical) {
			character = character == '\\' ? '/' : static_cast<char>(std::tolower(static_cast<unsigned char>(character)));
		}

		if (canonical.starts_with("data/")) {
			canonical.erase(0, 5);
		}
		if (canonical.starts_with("textures/")) {
			canonical.erase(0, 9);
		}

		return canonical;
	}

	// Covers textures/landscape/ and prefixed copies such as textures/pbr/landscape/
	bool IsInLandscapeDirectory(std::string_view a_canonical)
	{
		return a_canonical.starts_with(LandscapeDirectory) || a_canonical.find("/landscape/") != std::string_view::npos;
	}

	std::string_view GetFileName(std::string_view a_canonical)
	{
		const auto separator = a_canonical.rfind('/');
		return separator == std::string_view::npos ? a_canonical : a_canonical.substr(separator + 1);
	}

	// Cliff faces and mountain slabs tile like the ground, but no land texture record paints them.
	// Cliff root cards do not tile.
	bool IsCliffOrSlab(std::string_view a_fileName)
	{
		return a_fileName.starts_with("mountainslab") ||
		       (a_fileName.find("cliff") != std::string_view::npos && a_fileName.find("root") == std::string_view::npos);
	}
}

void TerrainVariation::DataLoaded()
{
	auto dataHandler = CS_ENGINE_READ(Data, RE::TESDataHandler::GetSingleton());
	if (dataHandler == nullptr) {
		logger::warn("TerrainVariation: No data handler, landscape texture path list unavailable; mesh support will not match any meshes");
		return;
	}

	const auto& landTextures = dataHandler->GetFormArray<RE::TESLandTexture>();

	const std::unique_lock lock(meshTextureMutex);

	landscapeDiffusePaths.clear();
	landscapeDiffuseFileNames.clear();
	meshTextureCache.clear();
	meshTextureKeepAlive.clear();

	auto addTextureSet = [this](RE::BGSTextureSet* textureSet) {
		if (textureSet == nullptr) {
			return;
		}

		const auto path = textureSet->GetTexturePath(RE::BSTextureSet::Texture::kDiffuse);
		if (path == nullptr || *path == '\0') {
			return;
		}

		auto canonical = CanonicaliseTexturePath(path);
		landscapeDiffuseFileNames.emplace(GetFileName(canonical));
		landscapeDiffusePaths.insert(std::move(canonical));
	};

	for (auto landTexture : landTextures) {
		if (landTexture == nullptr) {
			continue;
		}

		addTextureSet(landTexture->textureSet);
		addTextureSet(Util::GetSeasonalSwap(landTexture->textureSet));
	}

	logger::info("TerrainVariation: Collected {} landscape diffuse texture paths ({} file names) from {} land texture records", landscapeDiffusePaths.size(), landscapeDiffuseFileNames.size(), landTextures.size());
}

bool TerrainVariation::IsLandscapeDiffuseTexture(const RE::BSFixedString& a_name)
{
	const auto key = a_name.c_str();
	if (key == nullptr || *key == '\0') {
		return false;
	}

	{
		const std::shared_lock lock(meshTextureMutex);
		if (auto it = meshTextureCache.find(key); it != meshTextureCache.end()) {
			return it->second;
		}
	}

	const std::unique_lock lock(meshTextureMutex);
	auto [it, inserted] = meshTextureCache.try_emplace(key, false);
	if (inserted) {
		// Only cliff faces, mountain slabs and textures painted on the landscape surface qualify, so branches and
		// roots sharing a landscape/ subfolder with a ground texture are left alone. A mesh copy of a ground
		// texture in another landscape/ subfolder still matches by file name.
		const auto canonical = CanonicaliseTexturePath(key);
		const auto fileName = GetFileName(canonical);
		it->second = landscapeDiffusePaths.contains(canonical) ||
		             (IsInLandscapeDirectory(canonical) && (IsCliffOrSlab(fileName) || landscapeDiffuseFileNames.contains(std::string(fileName))));
		meshTextureKeepAlive.push_back(a_name);
		if (it->second) {
			logger::debug("TerrainVariation: Mesh variation enabled for texture {}", key);
		}
	}

	return it->second;
}

void TerrainVariation::LoadSettings(json& o_json)
{
	settings = o_json;
}

void TerrainVariation::SaveSettings(json& o_json)
{
	o_json = settings;
}

void TerrainVariation::RestoreDefaultSettings()
{
	settings = {};
}

bool TerrainVariation::DrawFailLoadMessage() const
{
	return false;
}
