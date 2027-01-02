#pragma once

#include "Buffer.h"
#include "ExtendedMaterials/LandCell.h"
#include "Snapshot/FrameSnapshot.h"

class TerrainPages;
struct LandscapeSeamsDrawn;
namespace RenderGraph::Frame
{
	class Inputs;
}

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

		uint EnableTerrainVT = 1;  // read once, at SetupResources
		uint pad[3]{};
	};
	STATIC_ASSERT_ALIGNAS_16(Settings);

	Settings settings;

	/** @brief Enables bLandSpecular INI setting when terrain parallax is active. */
	virtual void DataLoaded() override;

	/** @brief Draws the ImGui settings UI for complex material, parallax, and shadow options. */
	virtual void DrawSettings() override;
	virtual bool HasDebugSection() const override { return true; }
	virtual void DrawDebugSection() override;

	virtual void PostPostLoad() override;

	/** @brief Makes the terrain virtual texture and the LOD terrain when EnableTerrainVT is on. */
	virtual void SetupResources() override;

	/** @brief Rereads the LOD terrain and rebakes its pages when Seasons of Skyrim is loaded: a save can hold another season in the same worldspace. */
	virtual void GameLoaded() override;

	/** @brief The terrain pages read the land again: the new forms may be another load order's. */
	virtual void FormsReloaded() override;

	/** @brief Hands the terrain pages' lane this frame's view and land, and drops shader variants when TerrainVTActive() changed. */
	virtual void EarlyPrepass() override;

	/** @brief Bakes every page of the terrain virtual texture again. */
	virtual void ClearShaderCache() override;

	/**
	 * @brief Defines EM_TERRAIN_VT while TerrainVTActive(); without it landscape shaders blend their layers directly. Defines
	 * EM_LOD_TERRAIN_LAYERS while ExtendsTerrainIntoLod(); without it loaded land fades to its LOD diffuse at the grid's edge.
	 */
	virtual std::vector<std::pair<std::string_view, std::string_view>> GetShaderDefineOptions() override;

	/**
	 * @brief True while the terrain virtual texture exists and Drawcall Limit Fix draws the land on the GPU. Terrain Blending, when
	 * loaded and enabled, only decides whether objects also fade into the ground through the RVT.
	 */
	bool TerrainVTActive() const;
	/** @brief TerrainVTActive in a_in's revision, for a declaration that depends on DrawcallLimitFix::PipelineDependency(). */
	bool TerrainVTActiveIn(const RenderGraph::Frame::Inputs& a_in) const;

	/** @brief Mips to take off the upscaler's mip bias for the terrain pages (TerrainVT::BiasEase). Any thread. */
	float TerrainBiasEase() const;

	/** @brief True while LOD terrain draws the landscape layers; otherwise it draws its LOD textures and loaded terrain fades to them. Render thread. */
	bool ExtendsTerrainIntoLod() const { return loaded && settings.ExtendTerrainIntoLod && TerrainVTActive(); }
	/** @brief Whether loaded terrain fades to its LOD textures, as of the last EarlyPrepass. Any thread. */
	bool LoadedLandFades() const { return !loaded || landFades.load(std::memory_order_relaxed); }

	/** @brief What the terrain virtual texture reads of the game. */
	struct Block
	{
		static constexpr Snapshot::BlockId kId = Snapshot::BlockId::ExtendedMaterials;

		RE::FormID landWorldSpace = 0;
		std::vector<LandCell> landCells;
		std::shared_ptr<const LandscapeSeamsDrawn> seams;  // as of the update before
		bool operator==(const Block&) const = default;
	};

	/** @brief Game thread. */
	static void Capture(Snapshot::Builder& a_builder);

	/** @brief What a page holds depends on these: a change evicts every page. */
	uint64_t TerrainVTContentKey() const;

	bool terrainVTAtBoot = false;

	/// TerrainVTActive() and ExtendsTerrainIntoLod() at the last EarlyPrepass; unset before the first.
	std::optional<std::pair<bool, bool>> lastDefines;
	std::atomic<bool> landFades{ false };

	/// Null without the terrain virtual texture.
	std::shared_ptr<TerrainPages> terrainPages;

	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;
	virtual void RestoreDefaultSettings() override;
	virtual bool IsCore() const override { return true; };
};
