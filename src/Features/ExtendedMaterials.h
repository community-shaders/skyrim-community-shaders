#pragma once

#include "Buffer.h"
#include "ExtendedMaterials/HeightPyramidCache.h"
#include "ExtendedMaterials/LodTerrain.h"
#include "ExtendedMaterials/TerrainVT.h"
#include "ExtendedMaterials/TerrainVTBake.h"
#include "Snapshot/FrameSnapshot.h"

struct ExtendedMaterials : Feature
{
	virtual inline std::string GetName() override { return "Extended Materials"; }
	virtual std::string GetDisplayName() override { return T("feature.extended_materials.name", "Extended Materials"); }
	virtual inline std::string GetShortName() override { return "ExtendedMaterials"; }
	virtual inline std::string_view GetShaderDefineName() override { return "EXTENDED_MATERIALS"; }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kMaterials; }

	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.extended_materials.description", "Extended Materials adds advanced material effects including parallax occlusion mapping and complex material blending.\nThis feature enhances surface detail and depth perception for more realistic textures."),
			{ T("feature.extended_materials.key_feature_1", "Parallax occlusion mapping for depth"),
				T("feature.extended_materials.key_feature_2", "Complex material blending"),
				T("feature.extended_materials.key_feature_3", "Terrain heightmap support"),
				T("feature.extended_materials.key_feature_4", "Parallax shadows"),
				T("feature.extended_materials.key_feature_5", "Height-based texture blending") } };
	};

	/** @brief Returns true for Lighting and Grass shader types. */
	bool HasShaderDefine(RE::BSShader::Type shaderType) override;

	/** @brief Precompiles single-pass material projections on multilayer parallax meshes. */
	void GenerateShaderPermutations(RE::BSShader* shader) override;

	struct alignas(16) Settings
	{
		uint EnableComplexMaterial = 1;

		uint EnableParallax = 1;
		uint EnableTerrain = 0;
		uint EnableHeightBlending = 1;

		uint EnableShadows = 1;
		uint EnableParallaxWarpingFix = 1;

		uint pad[2]{};
	};
	STATIC_ASSERT_ALIGNAS_16(Settings);

	Settings settings;

	/** @brief Enables bLandSpecular INI setting when terrain parallax is active. */
	virtual void DataLoaded() override;

	/** @brief Draws the ImGui settings UI for complex material, parallax, and shadow options. */
	virtual void DrawSettings() override;
	virtual bool HasDebugSection() const override { return true; }
	virtual void DrawDebugSection() override;

	/** @brief Installs the projected multilayer hooks and the Terrain Blending hooks required by the terrain virtual texture. */
	virtual void PostPostLoad() override;

	/** @brief Creates the height pyramid array, the height cache, the LOD terrain and the terrain virtual texture resources. */
	virtual void SetupResources() override;

	/**
	 * @brief Moves the LOD terrain window and uploads its finished work (LodTerrain::Update), reads back
	 * the terrain virtual texture's feedback and evicts its pages over LOD cells that finished loading.
	 */
	virtual void EarlyPrepass() override;

	/** @brief Graph mode: hands the frame's terrain virtual texture pages to the graph (FinishGraphPages). */
	virtual void Prepass() override;

	/** @brief Drops the height pyramid and terrain virtual texture shaders so they recompile on next use. */
	virtual void ClearShaderCache() override;

	/**
	 * @brief Defines EM_TERRAIN_VT while TerrainVTActive(); without it landscape shaders blend their layers directly.
	 */
	virtual std::vector<std::pair<std::string_view, std::string_view>> GetShaderDefineOptions() override;

	/**
	 * @brief True while the terrain virtual texture has its resources, LOD terrain data and working bake: in graph mode Drawcall
	 * Limit Fix's GPU-driven land, else Terrain Blending's hooks, which collect the passes the bake replays (PostPostLoad installs
	 * them either way).
	 * Terrain Blending, when loaded and enabled, only decides whether objects also fade into the ground through the RVT.
	 */
	bool TerrainVTActive() const;

	/**
	 * @brief Resolves the current Lighting draw's height textures to height pyramid slices,
	 * building any pyramid seen for the first time, writes them to the permutation buffer and
	 * binds the pyramid array. Does nothing for non-Lighting draws.
	 * @param context Immediate context.
	 * @note Call from State::Draw before the permutation buffer is uploaded.
	 */
	void PrepareHeightPyramids(ID3D11DeviceContext* context);

	HeightPyramidCache heightPyramids;

	/**
	 * @brief Bakes the terrain virtual texture pages from the terrain passes Terrain Blending collected.
	 * @param passes The terrain passes drawn this frame.
	 * @param draw Draws passes[index] through the engine.
	 * @note Render thread, before the terrain passes draw (TerrainBlending::RenderTerrainBlendingPasses).
	 */
	void BakeTerrainVT(const std::vector<TerrainVTBake::TerrainPass>& passes, const std::function<void(size_t index)>& draw);

	/** @brief Extended Materials' snapshot block: what the graph's terrain virtual texture reads of the game, captured on the game thread. */
	struct Block
	{
		static constexpr Snapshot::BlockId kId = Snapshot::BlockId::ExtendedMaterials;

		RE::TESWorldSpace* landWorldSpace = nullptr;              // LandWorldSpace()
		std::vector<std::pair<int32_t, int32_t>> landCells;       // TerrainVTBake::LoadedLandCells()
		bool operator==(const Block&) const = default;
	};

	/** @brief Fills the block while the graph's terrain virtual texture runs. Registered with Snapshot::RegisterCapture in PostPostLoad. Game thread. */
	static void Capture(Snapshot::Builder& a_builder);

	/** @brief The worldspace whose LAND the player's exterior cell uses (parents that share land data), or null indoors. Game state. */
	static RE::TESWorldSpace* LandWorldSpace();

	/** @brief What a page holds depends on these: a change evicts every page. */
	uint64_t TerrainVTContentKey() const;

	/** @brief Graph mode: picks this frame's pages, ahead of the depth pass, after which Drawcall Limit Fix draws their loaded land. */
	void SelectGraphPages();

	/** @brief Graph mode: publishes the table entries of the pages whose land is there and hands them to ORGTerrainVT. */
	void FinishGraphPages();

	/// Graph mode: this frame's pages from SelectGraphPages until FinishGraphPages. A page's index is its scratch tile and land layer.
	std::vector<TerrainVT::Page> graphPages;
	/// Graph mode: whether the frame has land to page: an exterior behind no loading screen.
	bool graphLand = false;
	/// Graph mode: whether Drawcall Limit Fix drew the loaded land of graphPages this frame.
	bool graphLandDrawn = false;

	LodTerrain lodTerrain;
	/// TerrainVTActive() at the last EarlyPrepass; unset before the first.
	std::optional<bool> terrainVTWasActive;

	TerrainVT terrainVT;

	TerrainVTBake terrainVTBake;

	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;
	virtual void RestoreDefaultSettings() override;
	virtual bool IsCore() const override { return true; };
};
