#pragma once

#include "Feature.h"

/**
 * @brief Makes distant LOD for the load order with CS-LOD before the game reads its plugins, and fixes the large reference bugs.
 *
 * LOD is only made when the load order, its files or the settings changed since the last time. Its plugins are loaded last in
 * the same launch, whether plugins.txt has them or not.
 */
struct RuntimeDynamicLOD : Feature
{
	virtual inline std::string GetName() override { return "Runtime Dynamic LOD"; }
	virtual std::string GetDisplayName() override { return T("feature.runtime_dynamic_lod.name", "Runtime Dynamic LOD"); }
	virtual inline std::string GetShortName() override { return "RuntimeDynamicLOD"; }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kLandscapeAndTextures; }
	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.runtime_dynamic_lod.description", "Makes distant LOD for your load order when the game starts."),
			{ T("feature.runtime_dynamic_lod.key_feature_1", "Terrain, object, tree and grass LOD, remade only when the load order or a setting changes"),
				T("feature.runtime_dynamic_lod.key_feature_2", "Dynamic LOD when DynDOLOD NG's runtime is installed"),
				T("feature.runtime_dynamic_lod.key_feature_3", "Loads its plugins last, without sorting them"),
				T("feature.runtime_dynamic_lod.key_feature_4", "Fixes the large reference bugs that leave LOD visible on top of full models") } };
	}

	/** @brief Off until the user turns it on: it writes LOD into the Data folder and patches the engine. */
	virtual bool IsDisabledByDefault() const override { return true; }

	virtual void DrawSettings() override;
	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;
	virtual void RestoreDefaultSettings() override;
	virtual std::span<const Util::Settings::RestartFieldInfo> GetRestartRequiredFields() const override;

	/** @brief Fixes large references, then makes the LOD; the game's start waits for it behind a window with the progress. */
	virtual void PostPostLoad() override;

	struct Settings
	{
		bool MakeLOD = true;
		bool Terrain = true;
		bool Objects = true;
		bool Trees = true;
		bool Grass = false;
		bool Occlusion = false;
		bool GlowingWindows = false;
		bool DynamicLOD = true;
		bool FakeLights = false;
		bool LargeTrees = false;  ///< big trees become large references
		std::string Worldspaces;  ///< EditorIDs separated by commas; empty for every worldspace that has LOD
		bool FixLargeReferences = true;
	} settings;

private:
	enum class Outcome
	{
		NotRun,
		Made,
		UpToDate,
		OtherLOD,
		Stopped
	};

	/** @brief Makes the LOD, or finds it up to date, and has the game load its plugins. */
	void MakeLOD();
	void DrawStatus();

	/** @brief What this launch did; written before the menu can be opened, and not after. */
	struct Status
	{
		Outcome outcome = Outcome::NotRun;
		std::string detail;                ///< The other LOD's plugin, or why it stopped
		std::string problem;               ///< Why there's no dynamic LOD, or only the last launch's
		std::vector<std::string> plugins;  ///< LOD plugins the game loads, in order
		std::optional<bool> largeReferences;
	} status;

	bool remakeQueued = false;
};
