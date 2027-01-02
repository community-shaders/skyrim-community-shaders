#pragma once

#include <atomic>
#include <memory>
#include <shared_mutex>
#include <unordered_map>

/** @brief Provides extended terrain texture slot support for parallax mapping in terrain mods. */
struct TerrainHelper : Feature
{
private:
	static constexpr std::string_view MOD_ID = "143149";

public:
	virtual inline std::string GetName() override { return "Terrain Helper"; }
	virtual std::string GetDisplayName() override { return T("feature.terrain_helper.name", "Terrain Helper"); }
	/** @brief Returns the short identifier name. */
	virtual inline std::string GetShortName() override { return "TerrainHelper"; }
	virtual inline std::string_view GetShaderDefineName() override { return "TERRAIN_HELPER"; }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kLandscapeAndTextures; }

	/** @brief Returns a description and list of key features for the UI summary. */
	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.terrain_helper.description", "Provides enhanced terrain material support for terrain mods that require additional texture slots and parallax mapping capabilities."),
			{ T("feature.terrain_helper.key_feature_1", "Extended texture slot support for terrain materials"),
				T("feature.terrain_helper.key_feature_2", "Parallax mapping integration for terrain textures"),
				T("feature.terrain_helper.key_feature_3", "Automatic terrain material detection and setup"),
				T("feature.terrain_helper.key_feature_4", "Support for advanced terrain modifications"),
				T("feature.terrain_helper.key_feature_5", "Compatibility layer for terrain enhancement mods") } };
	};

	struct Settings
	{
	} settings;

	struct ExtendedSlots
	{
		std::array<RE::NiSourceTexturePtr, 6> parallax;
	};

	std::shared_mutex extendedSlotsMutex;
	// By a landscape material's hash. A block is never written once it is stored: a change stores a new one, and a reader that holds the
	// old one keeps its textures.
	std::unordered_map<uint32_t, std::shared_ptr<const ExtendedSlots>> extendedSlots;
	RE::FormID defaultLandTextureID = 0;  // TerrainHelper.esp's LandscapeDefault texture set
	std::atomic<bool> enabled = false;

	/** @brief Installs the TESObjectLAND material setup hook early for compatibility with TruePBR. */
	virtual void Load() override;
	/** @brief Looks up the default landscape texture set and enables the feature if found. */
	virtual void DataLoaded() override;
	/** @brief The texture set's ID may have changed, or the plugin been turned off. */
	virtual void FormsReloaded() override { DataLoaded(); }
	virtual std::string GetFeatureModLink() override { return MakeNexusModURL(MOD_ID); }

	/**
	 * @brief Extracts parallax textures from a land object's texture sets and caches them by material hash.
	 * @param land The land object whose quad textures are processed.
	 * @return True if the land object was valid and processed, false otherwise.
	 */
	bool TESObjectLAND_SetupMaterial(RE::TESObjectLAND* land);

	/** @brief Any thread. The height maps of the landscape material with hash a_hashKey, or null without any. */
	std::shared_ptr<const ExtendedSlots> SlotsOf(uint32_t a_hashKey);
};
