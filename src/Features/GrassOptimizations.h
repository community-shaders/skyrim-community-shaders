#pragma once

#include "Feature.h"

#include <ORGModuleServices/Async/PublishedValue.h>

/** @brief The grass settings, which Drawcall Limit Fix's draws read. */
struct GrassOptimizations : Feature
{
public:
	virtual inline std::string GetName() override { return "Grass Optimizations"; }
	virtual std::string GetDisplayName() override { return T("feature.grass_optimizations.name", "Grass Optimizations"); }
	virtual inline std::string GetShortName() override { return "GrassOptimizations"; }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kGrass; }

	/** @brief Returns a description and list of key features for the UI summary. */
	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.grass_optimizations.description", "Rewrites grass rendering around GPU-driven culling and instancing, consolidating thousands of engine draw calls into a handful of indirect draws and removing hidden grass before it costs anything."),
			{ T("feature.grass_optimizations.key_feature_1", "Consolidates per-shape grass draws into one instanced indirect draw per grass type"),
				T("feature.grass_optimizations.key_feature_2", "GPU compute culling of individual instances by frustum, distance and projected size"),
				T("feature.grass_optimizations.key_feature_3", "Hi-Z occlusion culling skips grass hidden behind objects before the vertex shader runs"),
				T("feature.grass_optimizations.key_feature_4", "Configurable render distance beyond the vanilla INI cap with density scaling"),
				T("feature.grass_optimizations.key_feature_5", "Optional mesh-swap LOD and simplified shading for distant grass") } };
	};

	// Grass Collision fades the bend out by then (nearFactor in GrassCollision.hlsli) and takes no actor farther away.
	static constexpr float kMaxCollisionDistance = 2048.0f;

	struct Settings
	{
		float FullDetailPixelSize = 10.0f;
		float MinDensity = 0.12f;
		float MeshCostBias = 0.25f;
		float CostBiasStartDistance = 6000.0f;
		float InvisibleFadeCull = 0.0f;
		float RenderDistanceOverride = 0.0f;
		bool EnableEdgeFade = true;
		float EdgeFadeFraction = 0.25f;
		bool EnableOcclusionCulling = true;
		float SimpleShadingPixelSize = 8.0f;
		// Occlusion bias as a fraction of view depth.
		float OcclusionDepthBias = 0.02f;
		float OcclusionTightness = 0.9f;
		float CollisionDistance = 2048.0f;
		bool EnableMeshLOD = true;
		bool EnableMidLOD = true;
		float MidLODPixelSize = 25.0f;
		bool EnableFarLOD = true;
		float FarLODPixelSize = 12.0f;
		float MeshLODBandPixels = 3.0f;
	};

	Settings settings;
	/** @brief The settings the draws use. Null until the first load, and without this feature. Any thread. */
	org::async::PublishedValue<const Settings> published;

	/** @brief The game's own grass, for the draws while nothing is published. */
	static Settings VanillaSettings();

	/** @brief Draws the ImGui settings panel for grass optimizations configuration. */
	virtual void DrawSettings() override;
	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;
	virtual void RestoreDefaultSettings() override;
};
