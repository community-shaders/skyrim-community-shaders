#pragma once

#include <cstdint>
#include <filesystem>

#include "Buffer.h"
#include "Snapshot/FrameSnapshot.h"
#include "Utils/Setting.h"

/** @brief Adds heightmap-based terrain shadow casting that updates dynamically with sun position. */
struct TerrainShadows : public Feature
{
public:
	TerrainShadows();

	virtual inline std::string GetName() override { return "Terrain Shadows"; }
	virtual std::string GetDisplayName() override { return T("feature.terrain_shadows.name", "Terrain Shadows"); }
	/** @brief Returns the short identifier name. */
	virtual inline std::string GetShortName() override { return "TerrainShadows"; }
	virtual inline std::string_view GetShaderDefineName() override { return "TERRAIN_SHADOWS"; }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kLandscapeAndTextures; }
	/** @brief Returns a description and list of key features for the UI summary. */
	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.terrain_shadows.description", "Adds realistic shadow casting from terrain features using heightmap data to create accurate terrain shadows that enhance depth perception and visual realism."),
			{ T("feature.terrain_shadows.key_feature_1", "Heightmap-based terrain shadow calculation"),
				T("feature.terrain_shadows.key_feature_2", "Dynamic shadow updates based on sun position"),
				T("feature.terrain_shadows.key_feature_3", "Support for custom heightmap files"),
				T("feature.terrain_shadows.key_feature_4", "Real-time shadow preprocessing and computation"),
				T("feature.terrain_shadows.key_feature_5", "Integration with existing shadow systems") } };
	};

	virtual inline bool HasShaderDefine(RE::BSShader::Type) override { return true; }

	struct Settings
	{
		CS::Setting<bool> EnableTerrainShadow = true;
	} settings;

	uint shadowUpdateIdx = 0;
	std::uint32_t timeJumpsSeen = 0;  // Block::timeJumps when a refresh was last asked for

	struct ShadowUpdateCB
	{
		float2 LightPxDir;   // direction on which light descends, from one pixel to next via dda
		float2 LightDeltaZ;  // per LightUVDir, upper penumbra and lower, should be negative
		uint StartPxCoord;
		float2 PxSize;
		float BlendWeight;
		float2 PosRange;
		float2 ZRange;
	} shadowUpdateCBData;
	static_assert(sizeof(ShadowUpdateCB) % 16 == 0);

	struct alignas(16) PerFrame
	{
		uint EnableTerrainShadow;
		float3 Scale;
		float2 ZRange;
		float2 Offset;
		float ZBlur;  // world-space half-width of the shadow transition
		float3 pad0;
	};
	STATIC_ASSERT_ALIGNAS_16(PerFrame);

	/** @brief Builds the per-frame constant buffer data with terrain shadow scale, offset, and z-range. */
	PerFrame GetCommonBufferData();

	/** @brief What the game thread captures. */
	struct Block
	{
		static constexpr Snapshot::BlockId kId = Snapshot::BlockId::TerrainShadows;

		std::string landWorldspace;  // editor ID, empty for none
		// How many jumps of the sky's time were complete, so that a refresh for one uses the direction after it.
		std::uint32_t timeJumps = 0;
		bool operator==(const Block&) const = default;
	};

	static void Capture(Snapshot::Builder& a_builder);

	/** @brief Checks whether a valid heightmap is loaded for the current worldspace. */
	bool IsHeightMapReady();
	/** @brief Checks whether shadows are enabled and the shadow height texture is computed for the current heightmap. */
	bool IsShadowMapReady();

	virtual void SetupResources() override;

	/** @brief Draws the ImGui settings panel for Terrain Shadows configuration. */
	virtual void DrawSettings() override;
	virtual bool HasDebugSection() const override { return true; }
	virtual void DrawDebugSection() override;

	/** @brief Loads the worldspace's heightmap and queues this frame's shadow update. */
	virtual void EarlyPrepass() override;
	/** @brief For a diagnostic capture. Render thread. */
	std::string DescribeState() const;
	/** @brief Installs event-driven time-change hooks. */
	virtual void PostPostLoad() override;
	/** @brief Registers engine time-change and player-cell event handlers. */
	virtual void DataLoaded() override;
	/** @brief Requests celestial synchronization after loading an existing save. */
	virtual void GameLoaded() override;
	/**
	 * @brief Queues the shadow update's stripes for the current sun direction.
	 * @param a_refreshImmediately Whether to update the full map without temporal blending.
	 */
	void UpdateShadow(bool a_refreshImmediately);

	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;

	virtual inline void RestoreDefaultSettings() override { settings = {}; }
	virtual bool IsCore() const override { return true; };
};