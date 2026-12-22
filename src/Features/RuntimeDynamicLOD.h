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
	virtual const void* GetBootValue(std::string_view a_jsonKey) const override;
	virtual const void* GetSettingsBlob() const override { return &settings; }
	virtual size_t GetSettingsBlobSize() const override { return sizeof(settings); }

	/** @brief Fixes large references, has the game choose its LOD4 terrain, then makes the LOD; the game's start waits for it behind a window with the progress. */
	virtual void PostPostLoad() override;

	bool WantsRenderPassSkipHook() const override { return !REL::Module::IsVR(); }
	/** @brief Drops LOD that something hides (BlockCulling). */
	bool ShouldSkipRenderPass(const RE::BSRenderPass* a_pass) override;
	/** @brief Takes the main view's opaque depth for the next frames' ShouldSkipRenderPass(). */
	void CaptureOccluders();
	void ClearShaderCache() override;
	bool HasDebugSection() const override { return true; }
	/** @brief Shows how much LOD is skipped. */
	void DrawDebugSection() override;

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

		bool SeasonWinter = false;
		bool SeasonSpring = false;
		bool SeasonSummer = false;
		bool SeasonAutumn = false;

		bool StochasticTerrain = true;
		float TerrainBrightness = 2.15f;                              ///< terrain.diffuseGain
		float UnderwaterDepth = 64.0f;                                ///< terrain.waterDelta
		float TerrainBias = -0.04f;                                   ///< terrain.diffuseBias
		std::array<int, 4> TerrainDiffuseSize{ 512, 256, 256, 128 };  ///< per terrain level: LOD4, 8, 16, 32
		std::array<int, 4> TerrainNormalSize{ 512, 256, 256, 128 };
		std::array<float, 4> TerrainMeshError{ 64.0f, 128.0f, 256.0f, 512.0f };  ///< terrain.maxError per level, in game units
		float TerrainSkirt = 256.0f;
		bool ProtectCellBorders = true;
		bool TerrainVertexColors = true;
		int TerrainFormat = 0;  ///< textureFormat: bc7, bc3, bc1, rgba8

		bool SkipHidden = true;  ///< LOD behind other things isn't drawn; takes effect at once

		int ObjectAtlasSize = 1024;  ///< objects.lodTileSize
		int BillboardSize = 256;     ///< trees.billboardSize

		bool SimplifyMissing = true;    ///< objects.generateMissing
		bool PreferPluginLOD = false;   ///< objects.preferRecordLod
		bool RemoveHiddenFaces = true;  ///< objects.hiddenFaceLevels
		int TransparentEdges = 0;       ///< objects.averageColor: off, create, force

		int TreeBillboards = 0;  ///< trees.billboards: missing, always, never
		int TreeModels = 0;      ///< trees.models: off, missing, all
		float LargeTreeSize = 400.0f;
		float TreeCrownBrightness = 1.0f;
		float TreeTrunkBrightness = 1.0f;

		float GrassDensity = 20.0f;
		int GrassMode = 1;  ///< 1: active-cell boundary, 2: large-reference boundary

		int OcclusionQuality = 2;

		int NearGrid = 11;  ///< dynamic LOD's near grid, odd
		int FarGrid = 21;   ///< dynamic LOD's far grid, odd, at least the near one

		int Threads = 0;                                ///< 0 to leave a quarter of the cores free
		bool OutputToMod = false;                       ///< LOD goes into a mod folder of its own instead of Data
		std::string OutputMod = "Runtime Dynamic LOD";  ///< That mod's folder name
		std::string ModsFolder;                         ///< The mod manager's mods folder; empty for the one found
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
	void DrawStatusCard();
	void DrawPresets();
	/** @brief The LOD layers as cards with power toggles, and the selected one's options. */
	void DrawLayers();
	void DrawTerrain();
	void DrawObjects();
	void DrawTrees();
	void DrawGrass();
	void DrawDynamic();
	void DrawOcclusion();
	void DrawGeneral();
	/** @brief How the feature works alongside DynDOLOD, Oculory and xLODGen. */
	void DrawOtherLODTools();
	/** @brief Where the LOD goes: Data, or a mod folder of its own. */
	void DrawOutput();

	/** @brief What this launch did; written before the menu can be opened, and not after. */
	struct Status
	{
		Outcome outcome = Outcome::NotRun;
		std::string detail;                ///< The other LOD's plugin, or why it stopped
		std::string problem;               ///< Why there's no dynamic LOD, or only the last launch's
		std::vector<std::string> plugins;  ///< LOD plugins the game loads, in order
		std::optional<bool> largeReferences;
		bool hidden = false;    ///< The output mod's LOD isn't in Data: the mod isn't active in the mod manager
		bool shadowed = false;  ///< Other LOD in Data, such as an older run's in MO2's overwrite, wins over the output mod's
	} status;

	std::optional<Settings> bootSettings;  ///< What this launch started with
	bool remakeQueued = false;
	int selectedLayer = 0;         ///< The layer card whose options show
	bool lod4Chosen = false;       ///< TerrainLOD4 picks the LOD4 terrain in game, so the generated one goes in a folder of its own
	int selectedTerrainLevel = 0;  ///< LOD4, 8, 16 or 32 in the terrain options
};
