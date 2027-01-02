#pragma once

#include "Utils/Setting.h"

#include <cstdint>

/** @brief Provides seamless depth-based blending between terrain and objects to eliminate harsh transitions. */
struct TerrainBlending : Feature
{
private:
	static constexpr std::string_view MOD_ID = "157076";

public:
	/** @brief The global is the only instance. */
	TerrainBlending();

	virtual inline std::string GetName() override { return "Terrain Blending"; }
	virtual std::string GetDisplayName() override { return T("feature.terrain_blending.name", "Terrain Blending"); }
	/** @brief Returns the short identifier name. */
	virtual inline std::string GetShortName() override { return "TerrainBlending"; }
	virtual inline std::string GetFeatureModLink() override { return MakeNexusModURL(MOD_ID); }
	virtual inline std::string_view GetShaderDefineName() override { return "TERRAIN_BLENDING"; }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kLandscapeAndTextures; }
	/** @brief Returns a description and list of key features for the UI summary. */
	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.terrain_blending.description", "Provides seamless blending between terrain and objects, eliminating harsh transitions where objects meet the ground for more natural-looking landscapes."),
			{ T("feature.terrain_blending.key_feature_1", "Seamless terrain-to-object blending transitions"),
				T("feature.terrain_blending.key_feature_2", "Advanced depth buffer manipulation for smooth integration"),
				T("feature.terrain_blending.key_feature_3", "Support for alternative terrain rendering modes"),
				T("feature.terrain_blending.key_feature_4", "Multi-pass rendering optimization for complex scenes"),
				T("feature.terrain_blending.key_feature_5", "Enhanced visual continuity in landscape interactions") } };
	};

	virtual inline bool HasShaderDefine(RE::BSShader::Type) override { return true; }

	/** @brief The settings block the shaders read (the FeatureData copy). Its layout is fixed. */
	struct GpuSettings
	{
		uint32_t Enabled = 1;
		uint32_t pad[3]{};
	};
	STATIC_ASSERT_ALIGNAS_16(GpuSettings);

	/** @brief The CPU settings. Enabled changes the frame's shape (the blend's client, the depth readers' source). */
	struct Settings
	{
		CS::Setting<std::uint32_t> Enabled = 1;
	};

	Settings settings;

	GpuSettings GetCommonBufferData() const;

	/**
	 * @brief Whether this frame blends: the adopted Enabled, so that every reader switches in one frame. Any thread.
	 */
	bool FrameEnabled() const;

	/** @brief Draws the ImGui settings panel for Terrain Blending configuration. */
	virtual void DrawSettings() override;
	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;

	virtual void SetupResources() override;

	/** @brief For a diagnostic capture. Render thread. */
	std::string DescribeState() const;
	virtual void PostPostLoad() override;
	/** @brief Disables the vanilla land fade INI setting after game data is loaded. */
	virtual void DataLoaded() override;

	/**
	 * @brief Whether terrain fades over objects by depth, so the blended depth textures are current. With the terrain virtual texture
	 * (ExtendedMaterials::TerrainVTActive) terrain draws opaque instead, and objects fade into the ground through its pages. Any thread.
	 */
	bool BlendsDepth() const;

	RE::NiPoint3 eyePosition;

	/**
	 * Distance from the eye to a terrain block's bound within which the block is drawn into the terrain depth and offset into the main
	 * depth. Drawcall Limit Fix's GPU test is the same.
	 */
	static constexpr float kBlendDistance = 1024.0f;

	/** @brief Runs a_render, the main depth pass, and then the blend. Render thread. */
	void AroundDepthPass(void (*a_render)(bool, bool), bool a1, bool a2);
};
