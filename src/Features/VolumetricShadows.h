#pragma once

/** @brief Provides downsampled VSM shadow maps for use by effects like particles and decals. */
struct VolumetricShadows : Feature
{
public:
	virtual inline std::string GetName() override { return "Volumetric Shadows"; }
	virtual std::string GetDisplayName() override { return T("feature.volumetric_shadows.name", "Volumetric Shadows"); }
	/** @brief Returns the short identifier used for file paths and logging. */
	virtual inline std::string GetShortName() override { return "VolumetricShadows"; }
	virtual inline std::string_view GetShaderDefineName() override { return "VOLUMETRIC_SHADOWS"; }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kLighting; }
	virtual bool IsCore() const override { return true; }
	/** @brief Indicates this feature appears in the settings menu. */
	virtual bool IsInMenu() const override { return true; }

	/** @brief Returns a summary description and list of key features for the UI. */
	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.volumetric_shadows.description", "Volumetric Shadows provides downsampled VSM shadow maps for use by effects like particles and decals.\nThis improves shadow quality on transparent objects with minimal performance impact."),
			{ T("feature.volumetric_shadows.key_feature_1", "Downsampled VSM shadows"),
				T("feature.volumetric_shadows.key_feature_2", "Gaussian blur filtering"),
				T("feature.volumetric_shadows.key_feature_3", "Multi-cascade support"),
				T("feature.volumetric_shadows.key_feature_4", "Optimized for effects rendering") } };
	};

	bool HasShaderDefine(RE::BSShader::Type shaderType) override;

	virtual void SetupResources() override;

	struct Settings
	{
		bool FocusShadows = true;  // the engine's focus shadows: the high-resolution shadow maps around the player and nearby actors
	};
	Settings settings;

	virtual void DrawSettings() override;
	/** @brief Reads the settings; a missing or malformed value keeps its default. Applies them once DataLoaded has run. */
	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;
	virtual void RestoreDefaultSettings() override;
	/** @brief Saves the engine's focus target limit and applies the settings. */
	virtual void DataLoaded() override;

	/** @brief Installs the hook that sizes the engine's volumetric lighting shadow maps. */
	virtual void PostPostLoad() override;

private:
	/** @brief Takes effect in the next frame. Does nothing before DataLoaded. */
	void ApplyFocusShadows() const;

	std::optional<std::uint32_t> engineFocusLimit;  // the limit as the engine set it from the INI, saved at DataLoaded
};
