#pragma once

#include <cstdint>

#include "Buffer.h"
#include "RenderGraph/ConstantFields.h"
#include "Snapshot/FrameSnapshot.h"
#include "Utils/Setting.h"

struct ScreenSpaceShadows : Feature
{
public:
	ScreenSpaceShadows();

	virtual inline std::string GetName() override { return "Screen Space Shadows"; }
	virtual std::string GetDisplayName() override { return T("feature.screen_space_shadows.name", "Screen Space Shadows"); }
	virtual inline std::string GetShortName() override { return "ScreenSpaceShadows"; }
	virtual inline std::string_view GetShaderDefineName() override { return "SCREEN_SPACE_SHADOWS"; }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kLighting; }

	/** @brief Returns a localized description and list of key features for the UI summary panel. */
	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.screen_space_shadows.description", "Screen Space Shadows enhances shadow quality by adding detailed contact shadows and improving shadow accuracy.\nThis technique adds fine-detail shadows that traditional shadow mapping might miss."),
			{ T("feature.screen_space_shadows.key_feature_1", "Enhanced contact shadows"),
				T("feature.screen_space_shadows.key_feature_2", "Improved shadow detail"),
				T("feature.screen_space_shadows.key_feature_3", "Better shadow accuracy"),
				T("feature.screen_space_shadows.key_feature_4", "Fine-scale shadow effects"),
				T("feature.screen_space_shadows.key_feature_5", "Configurable shadow contrast") } };
	}

	bool HasShaderDefine(RE::BSShader::Type shaderType) override;

	/** @brief Enable sets the raymarch pass, SampleCount the program. */
	struct BendSettings
	{
		float SurfaceThickness = 0.02f;
		float BilinearThreshold = 0.02f;
		float ShadowContrast = 1.0f;
		CS::Setting<std::uint32_t> Enable = 1;
		CS::Setting<std::uint32_t> SampleCount = 1;
	};

	BendSettings bendSettings;

	/** @brief Contact shadows for clustered local lights (the sun stays on Bend), kept short and traced without accumulation over frames. */
	struct LocalContactSettings
	{
		CS::Setting<bool> LocalContactEnable = true;  ///< On by default.
		CS::Setting<float> LocalContactStrength = 1.0f;
	};

	LocalContactSettings localContact;

	static constexpr uint32_t MAX_CONTACT_LIGHTS = 64;      ///< Mirrored in LocalContactCS.hlsl; one thread per light in its 8x8 groups.
	static constexpr float CONTACT_MAX_DISTANCE = 1024.0f;  ///< Mirrors MAX_DISTANCE in LocalContactCS.hlsl.

#include "ScreenSpaceShadows/LocalContactConstants.hlsli"

	/** @brief What the local contact shader reads: its constants and the lights after them. */
	struct LocalContactData
	{
		LocalContactConstants constants;
		ContactLight lights[MAX_CONTACT_LIGHTS];
	};

	/** @brief Fills the light list with the nearest lights in view. */
	void GatherContactLights(LocalContactData& a_data);

#include "ScreenSpaceShadows/RaymarchConstants.hlsli"

	virtual void SetupResources() override;

	/** @brief Draws the ImGui settings UI for screen-space shadow configuration. */
	virtual void DrawSettings() override;

	/** @brief The quantized sample count for a_multiplier (the setting, clamped to 1-4) at a_renderSize. */
	static uint ScaleSampleCount(uint a_multiplier, float2 a_renderSize);

	/** @brief The thread-group counts are the frame's own. */
	struct Dispatches
	{
		static constexpr uint32_t kMax = 8;  // Bend::DispatchList's capacity
		RaymarchConstants constants[kMax]{};
		uint32_t groups[kMax][3]{};
		uint32_t count = 0;
	};

	/**
	* @brief Whether a shader reads the sun's or moon's contact shadows, in the adopted snapshot: under a full sky, outside interior
	* cells. A worldspace without a sky keeps them, for its distant trees (DistantTree.hlsl).
	*/
	static bool SunShadowsRead();

	/** @brief This frame's raymarch dispatches. */
	Dispatches BuildDispatches() const;

	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;
	virtual void RestoreDefaultSettings() override;
};
