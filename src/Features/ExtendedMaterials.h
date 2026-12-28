#pragma once

#include "Buffer.h"
#include "ExtendedMaterials/HeightPyramidCache.h"
#include "ExtendedMaterials/LodTerrain.h"
#include "ExtendedMaterials/TerrainVT.h"
#include "ExtendedMaterials/TerrainVTBake.h"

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
		uint ExtendTerrainIntoLod = 1;
		uint EnableExtendedTerrainLodNoise = 0;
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

	/** @brief Rereads the LOD terrain and rebakes its pages when Seasons of Skyrim is loaded: a save can hold another season in the same worldspace. */
	virtual void GameLoaded() override;

	/**
	 * @brief Moves the LOD terrain window and uploads its finished work (LodTerrain::Update), reads back
	 * the terrain virtual texture's feedback and evicts its pages over LOD cells that finished loading.
	 */
	virtual void EarlyPrepass() override;

	/** @brief Drops the height pyramid and terrain virtual texture shaders so they recompile on next use. */
	virtual void ClearShaderCache() override;

	/**
	 * @brief Defines EM_TERRAIN_VT while TerrainVTActive(); without it landscape shaders blend their layers directly.
	 */
	virtual std::vector<std::pair<std::string_view, std::string_view>> GetShaderDefineOptions() override;

	/**
	 * @brief True while the terrain virtual texture has its resources, LOD terrain data and working bake, and Terrain Blending's
	 * hooks, which collect the passes the bake replays, are installed (PostPostLoad installs them either way).
	 * Terrain Blending, when loaded and enabled, only decides whether objects also fade into the ground through the RVT.
	 */
	bool TerrainVTActive() const;

	/** @brief True while LOD terrain draws the landscape layers; otherwise it draws its LOD textures and loaded terrain fades to them. */
	bool ExtendsTerrainIntoLod() const { return loaded && settings.ExtendTerrainIntoLod && TerrainVTActive(); }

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

	LodTerrain lodTerrain;
	/// Set by GameLoaded for the next EarlyPrepass, which runs on the render thread.
	std::atomic_bool terrainResetPending = false;
	/// TerrainVTActive() at the last EarlyPrepass; unset before the first.
	std::optional<bool> terrainVTWasActive;

	TerrainVT terrainVT;

	TerrainVTBake terrainVTBake;

	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;
	virtual void RestoreDefaultSettings() override;
	virtual bool IsCore() const override { return true; };
};
